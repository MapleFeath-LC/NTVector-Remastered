#include "VectorConsole.h"
#include "TimeUtils.h"           // 与其它模块共用的 NowMs

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#endif

namespace VectorConsole {
namespace {

#ifdef _WIN32
HANDLE g_hOut = INVALID_HANDLE_VALUE;
HANDLE g_hIn = INVALID_HANDLE_VALUE;
bool   g_isConsole = false;
bool   g_tuiActive = false;

DWORD  g_savedOutMode = 0;
UINT   g_savedOutCp = 0;
DWORD  g_savedInMode = 0;
bool   g_savedOutModeOk = false;
bool   g_savedInModeOk = false;
bool   g_cpSaved = false;

std::thread g_inputThread;
std::atomic<bool> g_inputStop{ false };
std::atomic<bool> g_relayouting{ false };

// stdout/stderr capture (see StartStdoutCapture below)
int  g_savedFdOut = -1;
int  g_savedFdErr = -1;
int  g_pipeRead = -1;
int  g_pipeWrite = -1;
std::thread g_readerThread;
std::atomic<bool> g_readerStop{ false };
#endif

// S25：以下是跨线程共享的布局/统计量，必须原子化。
//   - 渲染线程读 g_width/g_height/g_viewLeft/g_viewTop/g_uiRows 做逐行写屏；
//   - 输入线程在 resize / Relayout 时写 g_uiRows；
//   - Relayout 由渲染线程（Present）调用，但 HandleMouse/HandleKey 在输入线程上写；
//   - StdoutCapture 的读取线程递增 g_framesDrawn / g_logsAppended / g_writeFailures，
//     而 DumpStats/Relayout 在另一个线程读。
// 裸 int/long long 的并发读写是数据竞争（形式上 UB）。改用原子量后，单个读写
// 不再撕裂；注意**不要**把原子对象直接传给 printf 的变参（变参不做类类型转换，
// 会按对象布局传值），下面的 DumpStats 统一显式 load()。
std::atomic<int> g_width{ 100 };
std::atomic<int> g_height{ 30 };
std::atomic<int> g_viewLeft{ 0 };    // visible viewport origin inside the screen buffer
std::atomic<int> g_viewTop{ 0 };
std::atomic<int> g_uiRows{ 14 };
int  g_logScroll = 0;                // 0 == newest line visible at the bottom（受 g_mutex 保护）
std::atomic<long long> g_framesDrawn{ 0 };
std::atomic<long long> g_logsAppended{ 0 };
std::atomic<long long> g_writeFailures{ 0 };   // non-zero means drawing is silently failing

std::mutex g_mutex;        // guards g_logHistory / g_logScroll
std::mutex g_writeMutex;   // serialises header and log-pane console writes
std::deque<std::wstring> g_logHistory;

// 原实现每帧全量重绘 header、每条日志整屏重绘日志区，动画静止帧也照写不误，
// 日志突发时会把渲染线程顶住（画面卡顿）。这里：
//   - g_lastFrame：上一帧已绘制的 ANSI 帧，相同则跳过 ParseFrame + 整屏写入；
//   - g_logDirty：日志区脏标记，由 Present 每帧合并重绘一次（≤30Hz）；
//   - g_lastPresentMs：UI 存活心跳，日志在 UI 未运行时仍立即落地；
//   - g_forceRepaint：输入线程 resize 后强制重绘，避免缓存把旧画面留在屏上。
std::string g_lastFrame;                     // 仅渲染线程访问
bool g_lastFrameValid = false;               // 仅渲染线程访问
std::atomic<bool> g_forceRepaint{ false };
std::atomic<bool> g_logDirty{ false };
std::atomic<long long> g_lastPresentMs{ 0 };
// 滚动条拖动状态（仅输入线程读写）：grabOffset 为按下时鼠标落在滑块内的相对行，
// 抓滑块时原地起拖，只有点击轨道才把滑块中心移过去。
bool g_barDragging = false;
int g_barGrabOffset = 0;

using timeutil::NowMs;

// ------------------------------------------------------------------ encoding
#ifdef _WIN32
std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return std::wstring();
    int need = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    if (need <= 0) return std::wstring();
    std::wstring out((size_t)need, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], need);
    return out;
}

std::string WideToUtf8(const std::wstring& s) {
    if (s.empty()) return std::string();
    int need = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(),
                                   nullptr, 0, nullptr, nullptr);
    if (need <= 0) return std::string();
    std::string out((size_t)need, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(),
                        &out[0], need, nullptr, nullptr);
    return out;
}
#endif

// Removes ANSI escape sequences (used for log lines, which we re-colour
// ourselves or print plainly).
std::string StripAnsi(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if ((unsigned char)s[i] == 0x1B && i + 1 < s.size() && s[i + 1] == '[') {
            i += 2;
            while (i < s.size()) {
                char c = s[i++];
                if (c >= '@' && c <= '~') break;
            }
        } else {
            out.push_back(s[i++]);
        }
    }
    return out;
}

#ifdef _WIN32
// ------------------------------------------------------------------ grid model
struct Cell {
    wchar_t ch = L' ';
    WORD    attr = 7;
};

struct Grid {
    int rows = 0, cols = 0;
    std::vector<Cell> cells;
    Grid(int r, int c) : rows(r), cols(c), cells((size_t)r * c) {}
    Cell& at(int r, int c) { return cells[(size_t)r * cols + c]; }
};

WORD AttrForSgr(const std::vector<int>& params, WORD current) {
    WORD a = current;
    for (int p : params) {
        switch (p) {
        case 0:  a = 7;  break;                 // reset -> default white
        case 1:  a |= FOREGROUND_INTENSITY; break;
        case 22: a &= (WORD)~FOREGROUND_INTENSITY; break;
        case 30: a = (a & 0xF0) | 0; break;
        case 31: a = (a & 0xF0) | FOREGROUND_RED; break;
        case 32: a = (a & 0xF0) | FOREGROUND_GREEN; break;
        case 33: a = (a & 0xF0) | (FOREGROUND_RED | FOREGROUND_GREEN); break;
        case 34: a = (a & 0xF0) | FOREGROUND_BLUE; break;
        case 35: a = (a & 0xF0) | (FOREGROUND_RED | FOREGROUND_BLUE); break;
        case 36: a = (a & 0xF0) | (FOREGROUND_GREEN | FOREGROUND_BLUE); break;
        case 37: a = (a & 0xF0) | (FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE); break;
        default:
            if (p >= 90 && p <= 97) {
                WORD base = (WORD)(7 & 0);
                switch (p) {
                case 90: base = 0; break;
                case 91: base = FOREGROUND_RED; break;
                case 92: base = FOREGROUND_GREEN; break;
                case 93: base = FOREGROUND_RED | FOREGROUND_GREEN; break;
                case 94: base = FOREGROUND_BLUE; break;
                case 95: base = FOREGROUND_RED | FOREGROUND_BLUE; break;
                case 96: base = FOREGROUND_GREEN | FOREGROUND_BLUE; break;
                case 97: base = FOREGROUND_RED | FOREGROUND_GREEN | FOREGROUND_BLUE; break;
                }
                a = (WORD)((a & 0xF0) | base | FOREGROUND_INTENSITY);
            }
            break;
        }
    }
    return a;
}

// 近似 wcwidth：CJK/全角字符占 2 列。日志必须按显示列截断，否则中文日志
// 会越过最后一列的滚动条，甚至折行把整个日志区挤乱。
int CellWidth(wchar_t ch) {
    const unsigned int c = (unsigned int)ch;
    if (c < 0x1100) return 1;
    if (c <= 0x115F) return 2;                                // Hangul Jamo
    if (c >= 0x2E80 && c <= 0xA4CF && c != 0x303F) return 2;  // CJK / 假名
    if (c >= 0xAC00 && c <= 0xD7A3) return 2;                 // Hangul
    if (c >= 0xF900 && c <= 0xFAFF) return 2;                 // CJK 兼容
    if (c >= 0xFE30 && c <= 0xFE4F) return 2;                 // CJK 标点
    if (c >= 0xFF00 && c <= 0xFF60) return 2;                 // 全角
    if (c >= 0xFFE0 && c <= 0xFFE6) return 2;
    return 1;
}

// Parses the escape-coded frame that VectorUI produces into a cell grid.
// Handles CSI 2J (clear), CSI H / CSI r;cH (cursor), CSI ...m (attributes).
Grid ParseFrame(const std::string& frame) {
    Grid g(g_uiRows, g_width);
    WORD attr = 7;
    int row = 0, col = 0;

    size_t i = 0;
    while (i < frame.size()) {
        unsigned char c = (unsigned char)frame[i];
        if (c == 0x1B && i + 1 < frame.size() && frame[i + 1] == '[') {
            i += 2;
            std::string params;
            while (i < frame.size()) {
                char d = frame[i];
                if (d >= '@' && d <= '~') { ++i; break; }
                params.push_back(d);
                ++i;
            }
            char final = (i > 0) ? frame[i - 1] : 'm';
            if (final == 'm') {
                std::vector<int> nums;
                size_t start = 0;
                if (params.empty()) nums.push_back(0);
                while (start <= params.size()) {
                    size_t semi = params.find(';', start);
                    std::string tok = params.substr(start, semi == std::string::npos ? std::string::npos : semi - start);
                    nums.push_back(tok.empty() ? 0 : atoi(tok.c_str()));
                    if (semi == std::string::npos) break;
                    start = semi + 1;
                }
                attr = AttrForSgr(nums, attr);
            } else if (final == 'H' || final == 'f') {
                int r = 1, cc = 1;
                size_t semi = params.find(';');
                if (semi != std::string::npos) {
                    r = atoi(params.substr(0, semi).c_str());
                    cc = atoi(params.substr(semi + 1).c_str());
                }
                row = (r > 0 ? r - 1 : 0);
                col = (cc > 0 ? cc - 1 : 0);
            } else if (final == 'J') {
                if (!params.empty() && params[0] == '2') {
                    for (auto& cell : g.cells) { cell.ch = L' '; cell.attr = 7; }
                }
            }
            continue;
        }
        if (c == '\n') { ++row; col = 0; ++i; continue; }
        if (c == '\r') { col = 0; ++i; continue; }

        // decode one UTF-8 code point
        wchar_t wch = L'?';
        int extra = 0;
        unsigned int cp = 0;
        if (c < 0x80) { cp = c; extra = 0; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1Fu; extra = 1; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0Fu; extra = 2; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07u; extra = 3; }
        else { cp = c; extra = 0; }
        ++i;
        for (int k = 0; k < extra && i < frame.size(); ++k, ++i)
            cp = (cp << 6) | ((unsigned char)frame[i] & 0x3Fu);
        wch = (wchar_t)cp;

        // 宽字符（CJK/全角）占 2 个显示列。网格必须按显示列推进，并给右半格
        // 打上 L'\0' 标记（WriteRowRuns 会跳过它），否则整行会被“多写”若干列：
        // 行尾折到下一行、反复覆盖相邻行，表现为 UI 抖动，右侧内容也会错位。
        const int cw = CellWidth(wch);
        if (row >= 0 && row < g.rows && col >= 0 && col < g.cols) {
            if (cw == 2 && col + 1 < g.cols) {
                g.at(row, col).ch = wch;
                g.at(row, col).attr = attr;
                g.at(row, col + 1).ch = L'\0';   // 宽字符右半格：写屏时跳过
                g.at(row, col + 1).attr = attr;
            } else if (cw == 2) {
                // 最后两列放不下宽字符：用空格占位，避免写屏时越界折行。
                g.at(row, col).ch = L' ';
                g.at(row, col).attr = attr;
            } else {
                g.at(row, col).ch = wch;
                g.at(row, col).attr = attr;
            }
        }
        col += cw;
    }
    return g;
}

void WriteRowRuns(int row, const Cell* line, int count) {
    // Never touch the last column: writing into the final cell of the bottom
    // row makes conhost scroll the whole buffer by one line, which smears the
    // header down into the log pane.
    // S25：原子量参与三元表达式会被推导成 std::atomic<int>（拷贝构造已删除），
    // 必须先 load 成局部 int 再参与运算。
    const int widthNow = g_width.load();
    const int limit = (widthNow > 0) ? widthNow : 1;
    int n = count;
    if (n > limit) n = limit;

    COORD pos = { (SHORT)g_viewLeft, (SHORT)(g_viewTop + row) };
    if (!SetConsoleCursorPosition(g_hOut, pos)) ++g_writeFailures;
    //（每帧 13 行 × 2~3 段，原来每段一次堆分配）。
    std::wstring run;
    run.reserve((size_t)limit);
    int i = 0;
    while (i < n) {
        WORD a = line[i].attr;
        int j = i;
        run.clear();
        while (j < n && line[j].attr == a) {
            // L'\0' 是宽字符右半格的占位标记：宽字符写出去时已经占了这两列，
            // 再写一个空格会把整行推宽一列（行尾折行 → 抖动）。
            if (line[j].ch != L'\0') run.push_back(line[j].ch);
            ++j;
        }
        SetConsoleTextAttribute(g_hOut, a);
        DWORD written = 0;
        if (!WriteConsoleW(g_hOut, run.c_str(), (DWORD)run.size(), &written, nullptr))
            ++g_writeFailures;
        i = j;
    }
    // Pad the remainder so stale characters from earlier frames are erased.
    if (n < limit) {
        std::wstring pad((size_t)(limit - n), L' ');
        SetConsoleTextAttribute(g_hOut, 7);
        DWORD written = 0;
        if (!WriteConsoleW(g_hOut, pad.c_str(), (DWORD)pad.size(), &written, nullptr))
            ++g_writeFailures;
    }
    SetConsoleTextAttribute(g_hOut, 7);
}

// ------------------------------------------------------------------ geometry
// Returns true when the console viewport had to be pinned back to the origin.
bool QueryGeometry() {
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (!GetConsoleScreenBufferInfo(g_hOut, &csbi)) return false;

    // If SetConsoleScreenBufferSize could not shrink the buffer down to the
    // window, the console keeps native scrollback and the user can move the
    // viewport with the wheel or the scrollbar. Our drawing is viewport-relative,
    // so a moved viewport leaves the previous frame sitting in the buffer and
    // scrolling reveals a mess of leftover fragments. Pin the viewport back to
    // the origin every frame; the continuous repaint then erases the leftovers.
    bool pinned = false;
    if (csbi.srWindow.Top != 0 || csbi.srWindow.Left != 0) {
        SHORT w = (SHORT)(csbi.srWindow.Right - csbi.srWindow.Left + 1);
        SHORT h = (SHORT)(csbi.srWindow.Bottom - csbi.srWindow.Top + 1);
        SMALL_RECT win = { 0, 0, (SHORT)(w - 1), (SHORT)(h - 1) };
        if (SetConsoleWindowInfo(g_hOut, TRUE, &win)) {
            if (!GetConsoleScreenBufferInfo(g_hOut, &csbi)) {
                csbi.srWindow.Left = 0; csbi.srWindow.Top = 0;
                csbi.srWindow.Right = (SHORT)(w - 1);
                csbi.srWindow.Bottom = (SHORT)(h - 1);
            }
            pinned = true;
        }
    }

    g_width = csbi.srWindow.Right - csbi.srWindow.Left + 1;
    g_height = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
    g_viewLeft = csbi.srWindow.Left;
    g_viewTop = csbi.srWindow.Top;
    const int heightNow = g_height.load();
    if (g_uiRows > heightNow - 2) g_uiRows = (heightNow > 3) ? heightNow - 2 : 1;
    if (g_uiRows < 1) g_uiRows = 1;
    return pinned;
}

void ClampScroll() {
    int hist = (int)g_logHistory.size();
    int maxOff = hist > LogRows() ? hist - LogRows() : 0;
    if (g_logScroll > maxOff) g_logScroll = maxOff;
    if (g_logScroll < 0) g_logScroll = 0;
}

// 统一滑块几何：绘制与拖动共用同一套比例计算，避免两处公式漂移。
// hist = 历史行数，rows = 可视行数，scroll 0 = 最新、maxOff = 最旧。
void ComputeThumbGeometry(int hist, int rows, int scroll, int* outStart, int* outLen) {
    int start = 0;
    int len = 0;
    if (rows > 0) {
        if (hist <= 0) {
            len = 0;                       // 无历史：只画轨道
        }
        else if (hist <= rows) {
            len = rows;                    // 全部可见：滑块占满
        }
        else {
            const int maxOff = hist - rows;
            if (scroll < 0) scroll = 0;
            if (scroll > maxOff) scroll = maxOff;
            len = (int)((long long)rows * (long long)rows / (long long)hist);
            if (len < 1) len = 1;
            if (len > rows) len = rows;
            const int travel = rows - len;
            int fromTop = (int)((long long)travel * (long long)(maxOff - scroll) / (long long)maxOff);
            if (fromTop < 0) fromTop = 0;
            if (fromTop > travel) fromTop = travel;
            start = fromTop;
        }
    }
    if (outStart != nullptr) *outStart = start;
    if (outLen != nullptr) *outLen = len;
}

void RedrawLogPane() {
    QueryGeometry();
    int top = g_uiRows;
    int rows = g_height - top;
    if (rows <= 0) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    std::lock_guard<std::mutex> wlock(g_writeMutex);
    // 先清脏标记再读历史：清标记后新到的日志会重新置脏，不会丢刷新。
    g_logDirty.store(false, std::memory_order_relaxed);
    ClampScroll();

    int hist = (int)g_logHistory.size();
    int end = hist - g_logScroll;          // exclusive
    int begin = end - rows;
    if (begin < 0) begin = 0;

    // 拖动与滚轮共用 g_logScroll（0 = 最新，maxOff = 最旧），滑块位置按
    // 可视行数/历史行数比例计算；没有历史时只画轨道，不画满格滑块。
    const int widthNow = g_width.load();
    const int width = (widthNow > 0) ? widthNow : 1;
    const bool showBar = (width >= 4) && (rows > 0);
    const int textLimit = showBar ? width - 1 : width;
    int thumbStart = 0;
    int thumbLen = 0;
    if (showBar) ComputeThumbGeometry(hist, rows, g_logScroll, &thumbStart, &thumbLen);

    for (int r = 0; r < rows; ++r) {
        int idx = begin + r;
        std::wstring text;
        if (idx >= 0 && idx < end && idx < hist) text = g_logHistory[idx];
        // 按显示列截断 + 补齐：中文/全角字符占 2 列，不能按 wstring 长度算。
        int used = 0;
        size_t fit = 0;
        while (fit < text.size()) {
            const int w = CellWidth(text[fit]);
            if (used + w > textLimit) break;
            used += w;
            ++fit;
        }
        text.resize(fit);
        text.append((size_t)(textLimit - used), L' ');
        if (showBar) {
            const bool onThumb = (r >= thumbStart && r < thumbStart + thumbLen);
            text.push_back(onThumb ? L'█' : L'│');
        }
        COORD pos = { (SHORT)g_viewLeft, (SHORT)(g_viewTop + top + r) };
        SetConsoleCursorPosition(g_hOut, pos);
        SetConsoleTextAttribute(g_hOut, 7);
        DWORD written = 0;
        if (showBar) {
            // 文本只写 width-1 列，最后一列（滚动条）改用 FillConsoleOutput*
            // 直接写缓冲区：光标停在窗口内，不会因为“写到最后一格”触发
            // conhost 的自动折行；底行尤其危险——写穿最后一行会让整屏上卷
            // 一行，表现就是 UI 抖动。
            const DWORD textCells = (DWORD)(text.size() - 1);
            if (!WriteConsoleW(g_hOut, text.c_str(), textCells, &written, nullptr))
                ++g_writeFailures;
            COORD barPos = { (SHORT)(g_viewLeft + width - 1),
                             (SHORT)(g_viewTop + top + r) };
            // 用 WriteConsoleOutputW 一次性写入“字符 + 属性”：Fill 需要两次
            // 调用，30Hz 下同一格可能被重画两次，右侧滚动条反而会闪。
            CHAR_INFO barCell;
            barCell.Char.UnicodeChar = text.back();
            barCell.Attributes = 7;
            COORD one = { 1, 1 };
            COORD origin = { 0, 0 };
            SMALL_RECT barRect;
            barRect.Left = barPos.X;
            barRect.Top = barPos.Y;
            barRect.Right = barPos.X;
            barRect.Bottom = barPos.Y;
            WriteConsoleOutputW(g_hOut, &barCell, one, origin, &barRect);
        } else {
            if (!WriteConsoleW(g_hOut, text.c_str(), (DWORD)text.size(), &written, nullptr))
                ++g_writeFailures;
        }
    }
    SetConsoleTextAttribute(g_hOut, 7);
    g_relayouting = false;
}

// 由渲染线程每帧合并重绘一次；UI 未运行时立即重绘，保证日志照常落地。
void RequestLogRedraw() {
    const long long now = NowMs();
    const long long last = g_lastPresentMs.load(std::memory_order_relaxed);
    if (last != 0 && now - last <= 250) {
        g_logDirty.store(true, std::memory_order_relaxed);
    }
    else {
        RedrawLogPane();
    }
}

// 滚动条拖动：relRow 为日志区内的行下标（0 = 顶部 = 最旧）。
// 通过 g_barGrabOffset 保持「抓哪拖哪」：抓滑块不跳位，点轨道才居中。
// 结果写入 g_logScroll 后交给合并刷新，避免高频鼠标事件每次都整屏重绘。
void ScrollToBarRow(int relRow) {
    const int rows = LogRows();
    if (rows <= 0) return;
    int hist = 0;
    int scroll = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        hist = (int)g_logHistory.size();
        scroll = g_logScroll;
    }
    if (hist <= rows) return;
    if (relRow < 0) relRow = 0;
    if (relRow > rows - 1) relRow = rows - 1;

    int thumbLen = 0;
    ComputeThumbGeometry(hist, rows, scroll, nullptr, &thumbLen);
    const int travel = rows - thumbLen;
    if (travel <= 0) return;

    int fromTop = relRow - g_barGrabOffset;
    if (fromTop < 0) fromTop = 0;
    if (fromTop > travel) fromTop = travel;
    const int maxOff = hist - rows;
    int off = (int)((long long)maxOff * (long long)(travel - fromTop) / (long long)travel);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_logScroll == off) return;
        g_logScroll = off;
    }
    RequestLogRedraw();
}

void FullRedraw() {
    if (!g_isConsole) return;
    QueryGeometry();
    // resize 后帧内容可能恰好未变，缓存会把旧画面留在屏上；强制下一帧重绘。
    g_forceRepaint.store(true, std::memory_order_relaxed);
    RedrawLogPane();
}

// ----------------------------------------------------------------- export/copy
// F8 / F9：把整个日志历史（最多 5000 行）导出成文本文件或放进剪贴板。
// 两者都先做一次历史快照再释放锁，后续的编码/写文件不会挡住日志追加。
void SnapshotLogHistory(std::vector<std::wstring>& out) {
    std::lock_guard<std::mutex> lock(g_mutex);
    out.assign(g_logHistory.begin(), g_logHistory.end());
}

// F8：写 UTF-8 文本文件到当前工作目录，文件名带本地时间戳。
void ExportLogHistory() {
    std::vector<std::wstring> lines;
    SnapshotLogHistory(lines);

    SYSTEMTIME st;
    GetLocalTime(&st);
    char name[64];
    std::snprintf(name, sizeof(name), "vector-log-%04d%02d%02d-%02d%02d%02d.txt",
                  (int)st.wYear, (int)st.wMonth, (int)st.wDay,
                  (int)st.wHour, (int)st.wMinute, (int)st.wSecond);

    // 用宽字符路径打开：程序可能从含中文的目录启动，fopen 会按 ANSI 代码页
    // 解释窄路径而失败；同时把绝对路径回报到日志区，方便直接找到文件。
    wchar_t wname[64];
    int wi = 0;
    for (; wi < (int)sizeof(name) - 1 && name[wi] != '\0'; ++wi)
        wname[wi] = (wchar_t)(unsigned char)name[wi];
    wname[wi] = L'\0';

    wchar_t full[1024];
    const DWORD fullLen = GetFullPathNameW(wname, (DWORD)(sizeof(full) / sizeof(full[0])),
                                           full, nullptr);
    const wchar_t* target = (fullLen > 0) ? full : wname;

    FILE* f = _wfopen(target, L"wb");
    if (f == nullptr) {
        AppendLog("[UI] export failed: cannot create " + WideToUtf8(std::wstring(target)));
        return;
    }
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string utf8 = WideToUtf8(lines[i]);
        if (!utf8.empty()) std::fwrite(utf8.data(), 1, utf8.size(), f);
        std::fputs("\r\n", f);
    }
    std::fclose(f);

    AppendLog("[UI] log exported: " + WideToUtf8(std::wstring(target)) +
              " (" + std::to_string(lines.size()) + " lines)");
}

// F9：把同样的内容以 Unicode 文本放进剪贴板，方便直接粘贴到别处。
void CopyLogHistory() {
    std::vector<std::wstring> lines;
    SnapshotLogHistory(lines);

    std::wstring all;
    size_t total = 0;
    for (size_t i = 0; i < lines.size(); ++i) total += lines[i].size() + 2;
    all.reserve(total);
    for (size_t i = 0; i < lines.size(); ++i) {
        all += lines[i];
        all += L"\r\n";
    }

    if (!OpenClipboard(nullptr)) {
        AppendLog("[UI] copy failed: clipboard is busy");
        return;
    }
    EmptyClipboard();
    const size_t bytes = (all.size() + 1) * sizeof(wchar_t);
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (h == nullptr) {
        CloseClipboard();
        AppendLog("[UI] copy failed: out of memory");
        return;
    }
    void* p = GlobalLock(h);
    if (p == nullptr) {
        GlobalUnlock(h);
        GlobalFree(h);
        CloseClipboard();
        AppendLog("[UI] copy failed: cannot lock clipboard memory");
        return;
    }
    std::memcpy(p, all.c_str(), bytes);
    GlobalUnlock(h);
    if (!SetClipboardData(CF_UNICODETEXT, h)) {
        GlobalFree(h);   // 设置失败时所有权未转移，必须自己释放
        CloseClipboard();
        AppendLog("[UI] copy failed: SetClipboardData rejected");
        return;
    }
    CloseClipboard();

    char msg[128];
    std::snprintf(msg, sizeof(msg), "[UI] log copied to clipboard (%d lines)",
                  (int)lines.size());
    AppendLog(msg);
}

// ------------------------------------------------------------------ input
bool g_mouseCapture = false;

// Mouse-wheel scrolling and the console's native QuickEdit selection are
// mutually exclusive: ENABLE_MOUSE_INPUT hands the mouse to this process, so the
// console host stops doing drag-select + right-click copy. Keeping QuickEdit
// (the default) is what makes "select text and copy" work; --mouse-scroll opts
// into wheel scrolling instead, and F7 toggles between the two at runtime.
// Writes a raw VT sequence (used for the alternate-screen switch).
void WriteConsoleSeq(const wchar_t* seq) {
    if (g_hOut == INVALID_HANDLE_VALUE || seq == nullptr) return;
    size_t n = 0;
    while (seq[n]) ++n;
    DWORD written = 0;
    WriteConsoleW(g_hOut, seq, (DWORD)n, &written, nullptr);
}

void ApplyInputMode(bool mouseCapture) {
    if (!g_savedInModeOk || g_hIn == INVALID_HANDLE_VALUE) return;
    DWORD m = g_savedInMode | ENABLE_WINDOW_INPUT;
    if (mouseCapture) {
        m &= ~ENABLE_QUICK_EDIT_MODE;
        m |= ENABLE_EXTENDED_FLAGS | ENABLE_MOUSE_INPUT;
    } else {
        m &= ~ENABLE_MOUSE_INPUT;
    }
    SetConsoleMode(g_hIn, m);
    g_mouseCapture = mouseCapture;
}

void InputLoop() {
    HANDLE hIn = g_hIn;
    while (!g_inputStop.load()) {
        INPUT_RECORD rec;
        DWORD n = 0;
        if (!ReadConsoleInputW(hIn, &rec, 1, &n) || n == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            continue;
        }
        if (rec.EventType == MOUSE_EVENT) {
            const MOUSE_EVENT_RECORD& me = rec.Event.MouseEvent;
            if ((me.dwEventFlags & MOUSE_WHEELED) != 0) {
                if (g_mouseCapture) {
                    short delta = (short)HIWORD(me.dwButtonState);
                    ScrollLog(delta > 0 ? 3 : -3);
                }
            }
            else {
                const bool leftDown = (me.dwButtonState & FROM_LEFT_1ST_BUTTON_PRESSED) != 0;
                const int mx = (int)me.dwMousePosition.X - (int)g_viewLeft;
                const int my = (int)me.dwMousePosition.Y - (int)g_viewTop;
                const bool onBar = g_mouseCapture && g_width >= 4 &&
                                   mx == g_width - 1 && my >= g_uiRows && my < g_height;
                if ((me.dwEventFlags & MOUSE_MOVED) != 0) {
                    // 拖动中允许光标离开滚动条列，只按纵向位置换算，符合常见滚动条手感。
                    if (g_barDragging) {
                        if (leftDown) ScrollToBarRow(my - g_uiRows);
                        else g_barDragging = false;
                    }
                }
                else if (leftDown) {
                    if (onBar) {
                        g_barDragging = true;
                        int hist = 0;
                        int scroll = 0;
                        {
                            std::lock_guard<std::mutex> lock(g_mutex);
                            hist = (int)g_logHistory.size();
                            scroll = g_logScroll;
                        }
                        int tStart = 0;
                        int tLen = 0;
                        ComputeThumbGeometry(hist, LogRows(), scroll, &tStart, &tLen);
                        const int relRow = my - g_uiRows;
                        if (tLen > 0 && relRow >= tStart && relRow < tStart + tLen) {
                            g_barGrabOffset = relRow - tStart;   // 抓住滑块，原地起拖
                        }
                        else {
                            g_barGrabOffset = tLen / 2;          // 点轨道：滑块居中跳到该行
                            ScrollToBarRow(relRow);
                        }
                    }
                }
                else {
                    g_barDragging = false;
                }
            }
        } else if (rec.EventType == KEY_EVENT && rec.Event.KeyEvent.bKeyDown) {
            // Scrollback navigation so history is reachable without a mouse.
            int page = LogRows() > 1 ? LogRows() - 1 : 1;
            switch (rec.Event.KeyEvent.wVirtualKeyCode) {
            case VK_PRIOR: ScrollLog(page);  break;   // PageUp
            case VK_NEXT:  ScrollLog(-page); break;   // PageDown
            case VK_UP:    ScrollLog(1);     break;
            case VK_DOWN:  ScrollLog(-1);    break;
            case VK_HOME:  ScrollLog(1 << 20);  break;  // oldest
            case VK_END:   ScrollLog(-(1 << 20)); break; // newest
            case VK_F7:                                 // toggle mouse capture
                ApplyInputMode(!g_mouseCapture);
                AppendLog(g_mouseCapture
                    ? "[UI] mouse scrolling ON  - wheel / drag the right scrollbar; hold Shift to select text"
                    : "[UI] mouse scrolling OFF - drag to select, right-click to copy");
                break;
            case VK_F8:  ExportLogHistory(); break;   // 导出全部日志到文件
            case VK_F9:  CopyLogHistory();   break;   // 复制全部日志到剪贴板
            default: break;
            }
        } else if (rec.EventType == WINDOW_BUFFER_SIZE_EVENT) {
            g_relayouting = true;
            FullRedraw();
        }
    }
}

// stdout/stderr capture
//
// （完整说明见 _comment_backup 同名文件）
void ReaderLoop() {
    char buf[4096];
    std::string pending;
    while (!g_readerStop.load()) {
        int got = _read(g_pipeRead, buf, (unsigned)sizeof(buf));
        if (got <= 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            continue;
        }
        pending.append(buf, (size_t)got);
        size_t pos;
        while ((pos = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            pending.erase(0, pos + 1);
            AppendLog(line);
        }
    }
}

void StartStdoutCapture() {
    if (g_pipeRead >= 0) return;
    int fds[2] = { -1, -1 };
    if (_pipe(fds, 65536, _O_BINARY) != 0) return;
    g_pipeRead = fds[0];
    g_pipeWrite = fds[1];
    g_savedFdOut = _dup(1);
    g_savedFdErr = _dup(2);
    _dup2(g_pipeWrite, 1);
    _dup2(g_pipeWrite, 2);

    // Once stdout is a pipe instead of a console, both the CRT and the embedded
    // Python interpreter switch to *block* buffering, which holds plugin output
    // back (or loses it entirely) and, for Python, also switches the text
    // encoding to the ANSI code page. Force immediate, UTF-8 output so plugin
    // lines reach the log pane line by line and Chinese does not turn to mush.
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    _putenv_s("PYTHONUNBUFFERED", "1");
    _putenv_s("PYTHONIOENCODING", "utf-8");

    g_readerStop = false;
    g_readerThread = std::thread(ReaderLoop);
}

void StopStdoutCapture() {
    if (g_pipeRead < 0) return;
    g_readerStop = true;
    if (g_pipeWrite >= 0) {
        // Wake the blocking _read so the thread can observe the stop flag.
        const char nl = '\n';
        _write(g_pipeWrite, &nl, 1);
    }
    if (g_readerThread.joinable()) g_readerThread.join();
    if (g_savedFdOut >= 0) { _dup2(g_savedFdOut, 1); _close(g_savedFdOut); g_savedFdOut = -1; }
    if (g_savedFdErr >= 0) { _dup2(g_savedFdErr, 2); _close(g_savedFdErr); g_savedFdErr = -1; }
    if (g_pipeRead >= 0) { _close(g_pipeRead); g_pipeRead = -1; }
    if (g_pipeWrite >= 0) { _close(g_pipeWrite); g_pipeWrite = -1; }
}
#endif // _WIN32

} // namespace

// Output setup (always on)
bool SetupOutput() {
#ifdef _WIN32
    // Console window / tab title. Done first so it applies even when stdout is
    // not a console (the title is independent of the output handle).
    SetConsoleTitleW(L"NTVector");

    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD mode = 0;
    if (GetConsoleMode(h, &mode)) {
        g_savedOutMode = mode;
        g_savedOutModeOk = true;
        // Interpret ANSI colours (Logger emits them) instead of printing "[0m".
        SetConsoleMode(h, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        // The application is compiled with /utf-8, so its literals are UTF-8
        // bytes; the console must decode them as UTF-8.
        g_savedOutCp = GetConsoleOutputCP();
        g_cpSaved = (g_savedOutCp != 0);
        SetConsoleOutputCP(CP_UTF8);
        return true;
    }
#endif
    return false;
}

void RestoreOutput() {
#ifdef _WIN32
    if (g_cpSaved) SetConsoleOutputCP(g_savedOutCp);
    if (g_savedOutModeOk && g_hOut != INVALID_HANDLE_VALUE)
        SetConsoleMode(g_hOut, g_savedOutMode);
#endif
}

// Two-region TUI
bool IsConsole() {
#ifdef _WIN32
    return g_isConsole;
#else
    return false;
#endif
}

bool Active() {
#ifdef _WIN32
    return g_tuiActive;
#else
    return false;
#endif
}

bool Init(int uiRows, bool mouseScroll) {
#ifdef _WIN32
    // Open our OWN console handles. StartStdoutCapture() below calls _dup2() to
    // point fd 1/2 at a pipe, and the CRT closes the handle that fd 1 wrapped --
    // which is exactly the handle GetStdHandle(STD_OUTPUT_HANDLE) returns. Any
    // drawing through that handle would then fail silently. CONOUT$/CONIN$ give
    // us independent handles that _dup2() cannot invalidate.
    g_hOut = CreateFileA("CONOUT$", GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING, 0, nullptr);
    if (g_hOut == INVALID_HANDLE_VALUE) g_hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    g_hIn = CreateFileA("CONIN$", GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                        OPEN_EXISTING, 0, nullptr);
    if (g_hIn == INVALID_HANDLE_VALUE) g_hIn = GetStdHandle(STD_INPUT_HANDLE);

    DWORD mode = 0;
    if (g_hOut == INVALID_HANDLE_VALUE || !GetConsoleMode(g_hOut, &mode)) {
        g_isConsole = false;   // redirected: fall back to raw byte output
        g_uiRows = uiRows > 0 ? uiRows : 14;
        return false;
    }
    g_isConsole = true;
    g_uiRows = uiRows > 0 ? uiRows : 14;
    SetupOutput();

    // Switch to the alternate screen buffer -- what full-screen TUI apps do.
    // Windows Terminal keeps its OWN scrollback, independent of the console
    // screen buffer: shrinking the buffer and pinning the viewport (both of
    // which we already do) does NOT stop the wheel from scrolling back through
    // every frame we have painted, which shows up as a stack of leftover header
    // fragments. The alternate screen has no scrollback at all, so scrolling
    // cannot reveal anything; log history lives in our own log pane instead.
    WriteConsoleSeq(L"\x1b[?1049h");

    // Make the buffer exactly the window height so the console never scrolls on
    // its own -- the header must stay pinned and only the log pane may move.
    // SetConsoleScreenBufferSize refuses to shrink below the window, so first
    // grow if needed, then move the window to the origin, then shrink.
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (GetConsoleScreenBufferInfo(g_hOut, &csbi)) {
        SHORT winW = csbi.srWindow.Right - csbi.srWindow.Left + 1;
        SHORT winH = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;

        SHORT wantW = (SHORT)(winW + 1);
        if (csbi.dwSize.X < wantW || csbi.dwSize.Y < winH) {
            COORD grow = { (SHORT)(csbi.dwSize.X < wantW ? wantW : csbi.dwSize.X),
                           (SHORT)(csbi.dwSize.Y < winH ? winH : csbi.dwSize.Y) };
            SetConsoleScreenBufferSize(g_hOut, grow);
        }

        SMALL_RECT win = { 0, 0, (SHORT)(winW - 1), (SHORT)(winH - 1) };
        SetConsoleWindowInfo(g_hOut, TRUE, &win);

        // One column wider than the window. Writing the last *visible* column
        // then leaves the cursor inside the buffer instead of wrapping to the
        // next line (which would scroll the whole screen). With that safety we
        // can paint every visible cell, so no stale characters survive in the
        // rightmost column. If the shrink still fails, QueryGeometry() pins the
        // viewport every frame so native scrollback cannot smear the UI.
        COORD buf = { wantW, winH };
        SetConsoleScreenBufferSize(g_hOut, buf);
    }
    QueryGeometry();

    // Hide the cursor and clear.
    CONSOLE_CURSOR_INFO ci;
    if (GetConsoleCursorInfo(g_hOut, &ci)) {
        ci.bVisible = FALSE;
        SetConsoleCursorInfo(g_hOut, &ci);
    }
    // Clear row by row, one column short of the width, so the clear itself can
    // never write the bottom-right cell (which would scroll the buffer).
    DWORD written = 0;
    // 不能用 std::max：windows.h 把 max 定义成宏。
    const int clearCols = g_width.load();
    const DWORD clearW = (DWORD)(clearCols > 0 ? clearCols : 1);
    for (int r = 0; r < g_height; ++r) {
        COORD c = { (SHORT)g_viewLeft, (SHORT)(g_viewTop + r) };
        FillConsoleOutputCharacterW(g_hOut, L' ', clearW, c, &written);
        FillConsoleOutputAttribute(g_hOut, 7, clearW, c, &written);
    }

    // Input: keyboard scrollback always; mouse-wheel scrolling is opt-in because
    // capturing the mouse disables the console's own drag-select + copy.
    // 拖动状态必须在输入线程启动前复位，避免与 InputLoop 并发读写。
    g_barDragging = false;
    g_barGrabOffset = 0;
    DWORD inMode = 0;
    if (g_hIn != INVALID_HANDLE_VALUE && GetConsoleMode(g_hIn, &inMode)) {
        g_savedInMode = inMode;
        g_savedInModeOk = true;
        ApplyInputMode(mouseScroll);
        g_inputStop = false;
        g_inputThread = std::thread(InputLoop);
    }

    // Take over fd 1/2 so printf / puts / Python print() land in the log pane
    // instead of writing to the console and scrolling the header away.
    StartStdoutCapture();

    g_tuiActive = true;
    // 新控制台会话：清掉上一会话的帧缓存并强制首帧重绘。
    g_lastFrame.clear();
    g_lastFrameValid = false;
    g_forceRepaint.store(true, std::memory_order_relaxed);
    g_logDirty.store(false, std::memory_order_relaxed);
    // 立即画出空日志区（含右侧滚动条轨道），不必等第一条日志。
    RedrawLogPane();
    AppendLog("[UI] F7 mouse capture | F8 export log | F9 copy log");
    return true;
#else
    (void)uiRows;
    (void)mouseScroll;
    g_uiRows = uiRows > 0 ? uiRows : 14;
    return false;
#endif
}

void Shutdown() {
#ifdef _WIN32
    StopStdoutCapture();
    if (g_inputThread.joinable()) {
        g_inputStop = true;
        // Nudge the blocking ReadConsoleInput by writing an input event.
        if (g_hIn != INVALID_HANDLE_VALUE) {
            INPUT_RECORD rec;
            ZeroMemory(&rec, sizeof(rec));
            rec.EventType = FOCUS_EVENT;
            rec.Event.FocusEvent.bSetFocus = TRUE;
            DWORD w = 0;
            WriteConsoleInputW(g_hIn, &rec, 1, &w);
        }
        g_inputThread.join();
    }
    if (g_hIn != INVALID_HANDLE_VALUE && g_savedInModeOk) SetConsoleMode(g_hIn, g_savedInMode);
    if (g_hOut != INVALID_HANDLE_VALUE) {
        CONSOLE_CURSOR_INFO ci;
        if (GetConsoleCursorInfo(g_hOut, &ci)) {
            ci.bVisible = TRUE;
            SetConsoleCursorInfo(g_hOut, &ci);
        }
        COORD origin = { 0, (SHORT)(g_height - 1) };
        SetConsoleCursorPosition(g_hOut, origin);
    }
    g_tuiActive = false;
    // Leave the alternate screen (must happen while VT processing is still on).
    WriteConsoleSeq(L"\x1b[?1049l");
    RestoreOutput();
#endif
}

void SetUiRows(int rows) {
    if (rows < 1) rows = 1;
#ifdef _WIN32
    const int heightNow = g_height.load();
    if (g_isConsole && rows > heightNow - 2) rows = (heightNow > 3) ? heightNow - 2 : 1;
#endif
    g_uiRows = rows;
#ifdef _WIN32
    if (g_tuiActive) FullRedraw();
#endif
}

int UiRows() { return g_uiRows; }

int LogRows() {
    int r = g_height - g_uiRows;
    return r > 0 ? r : 0;
}

void Present(const std::string& ansiFrame) {
#ifdef _WIN32
    if (!g_isConsole) {
        std::fwrite(ansiFrame.data(), 1, ansiFrame.size(), stdout);
        std::fflush(stdout);
        return;
    }
    g_lastPresentMs.store(NowMs(), std::memory_order_relaxed);
    const bool pinned = QueryGeometry();
    const bool force = g_forceRepaint.exchange(false, std::memory_order_relaxed);
    // 相同帧跳过 ParseFrame 与整屏 WriteConsoleW，写入量约减半；视口被挪动
    //（pinned）或 resize（force）时仍照常重绘，不会留下旧画面。
    if (!pinned && !force && g_lastFrameValid && ansiFrame == g_lastFrame) {
        if (g_logDirty.load(std::memory_order_relaxed)) RedrawLogPane();
        return;
    }
    g_lastFrame = ansiFrame;
    g_lastFrameValid = true;
    Grid g = ParseFrame(ansiFrame);
    {
        std::lock_guard<std::mutex> wlock(g_writeMutex);
        ++g_framesDrawn;
        for (int r = 0; r < g.rows; ++r) {
            WriteRowRuns(r, g.cells.data() + (size_t)r * g.cols, g.cols);
        }
    }
    // After re-pinning, rows below the header may still hold fragments from the
    // old viewport position, so repaint the pane too (outside the write lock).
    if (pinned) RedrawLogPane();
    // 日志区脏标记：每帧最多合并刷新一次，日志突发不再逐条整屏重绘。
    if (g_logDirty.load(std::memory_order_relaxed)) RedrawLogPane();
#else
    std::fwrite(ansiFrame.data(), 1, ansiFrame.size(), stdout);
    std::fflush(stdout);
#endif
}

// ------------------------------------------------------------------ log pane
void AppendLog(const std::string& utf8Line) {
#ifdef _WIN32
    if (!g_isConsole) {
        std::fwrite(utf8Line.data(), 1, utf8Line.size(), stdout);
        std::fputc('\n', stdout);
        std::fflush(stdout);
        return;
    }
    std::wstring w = Utf8ToWide(StripAnsi(utf8Line));
    // 制表符按控制台 8 列制表位展开会超出日志区宽度，把行挤到下一行并覆盖滚动条；
    // 统一展开为 4 个空格，保证「按显示列截断」的宽度假设成立。
    if (w.find(L'\t') != std::wstring::npos) {
        std::wstring expanded;
        expanded.reserve(w.size() + 8);
        for (size_t i = 0; i < w.size(); ++i) {
            if (w[i] == L'\t') expanded.append(4, L' ');
            else expanded.push_back(w[i]);
        }
        w.swap(expanded);
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_logHistory.push_back(std::move(w));
        ++g_logsAppended;
        const size_t kMaxHistory = 5000;
        while (g_logHistory.size() > kMaxHistory) g_logHistory.pop_front();
        // If the user is scrolled back, keep their view stable.
        if (g_logScroll > 0) ++g_logScroll;
    }
    // 第 102/103 轮：日志突发合并刷新，见 RequestLogRedraw。
    RequestLogRedraw();
#else
    std::fwrite(utf8Line.data(), 1, utf8Line.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
#endif
}

void ScrollLog(int deltaLines) {
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_logScroll += deltaLines;
    }
#ifdef _WIN32
    // 与日志/拖动共用合并入口：UI 正在刷新时每帧最多重绘一次，
    // 连续滚轮或按住方向键不会每个事件都整屏重写。
    RequestLogRedraw();
#endif
}

int LogScrollOffset() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_logScroll;
}

// ------------------------------------------------------------------- logger
// Instead of modifying Logger, redirect std::cout's streambuf: everything the
// application logs through std::cout then lands in the log pane rather than
// being written over the animated header.
namespace {
bool g_sinkInstalled = false;

class PaneStreambuf : public std::streambuf {
public:
    std::streambuf* saved = nullptr;

protected:
    int_type overflow(int_type ch) override {
        if (ch == traits_type::eof()) return traits_type::not_eof(ch);
        // S59：std::cout 会被多个线程写（收包线程、Python 线程、主线程的 LOG），
        // line_ 是共享的累积缓冲 —— 无锁并发 append/clear 会撕裂字符串（内容错乱
        // 甚至堆破坏）。整个「拼行 + 提交」在同一把锁内完成，提交顺序即写入顺序。
        std::lock_guard<std::mutex> lk(lineMutex_);
        char c = (char)ch;
        if (c == '\n') {
            AppendLog(line_);
            line_.clear();
        } else if (c != '\r') {
            line_.push_back(c);
        }
        return ch;
    }

    std::streamsize xsputn(const char* s, std::streamsize n) override {
        // 原来的实现每输出一个字节就要一次虚调用 + 分支，长日志行（插件刷屏、
        // 堆栈/协议转储）会把日志线程拖成纯函数调用开销。
        std::lock_guard<std::mutex> lk(lineMutex_);
        std::streamsize start = 0;
        for (std::streamsize i = 0; i < n; ++i) {
            const char c = s[i];
            if (c == '\n') {
                if (i > start) line_.append(s + start, (size_t)(i - start));
                AppendLog(line_);
                line_.clear();
                start = i + 1;
            }
            else if (c == '\r') {
                if (i > start) line_.append(s + start, (size_t)(i - start));
                start = i + 1;
            }
        }
        if (n > start) line_.append(s + start, (size_t)(n - start));
        return n;
    }

private:
    std::mutex lineMutex_;   // guards line_（S59）
    std::string line_;
};

PaneStreambuf g_paneBuf;
} // namespace

void InstallLoggerSink() {
    if (g_sinkInstalled) return;
    g_paneBuf.saved = std::cout.rdbuf(&g_paneBuf);
    g_sinkInstalled = true;
}

void RemoveLoggerSink() {
    if (!g_sinkInstalled) return;
    if (g_paneBuf.saved) std::cout.rdbuf(g_paneBuf.saved);
    g_sinkInstalled = false;
}

bool LoggerSinkInstalled() { return g_sinkInstalled; }

// Diagnostics
void DumpDiagnostics(const std::string& path) {
#ifdef _WIN32
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    fprintf(f, "VectorConsole diagnostics\n");
    fprintf(f, "  isConsole    = %d\n", g_isConsole ? 1 : 0);
    fprintf(f, "  tuiActive    = %d\n", g_tuiActive ? 1 : 0);
    // S25：原子量不能直接进变参（阴式转换在 ... 里不生效），先 load 成局部值。
    const int  dWidth = g_width.load();
    const int  dHeight = g_height.load();
    const int  dViewLeft = g_viewLeft.load();
    const int  dViewTop = g_viewTop.load();
    const int  dUiRows = g_uiRows.load();
    const long long dFrames = g_framesDrawn.load();
    const long long dLogs = g_logsAppended.load();
    const long long dFail = g_writeFailures.load();
    fprintf(f, "  width        = %d\n", dWidth);
    fprintf(f, "  height       = %d\n", dHeight);
    fprintf(f, "  viewport     = (%d,%d)\n", dViewLeft, dViewTop);
    fprintf(f, "  uiRows       = %d\n", dUiRows);
    fprintf(f, "  logRows      = %d\n", LogRows());
    fprintf(f, "  logHistory   = %d\n", (int)g_logHistory.size());
    fprintf(f, "  logScroll    = %d\n", g_logScroll);
    fprintf(f, "  framesDrawn  = %lld\n", dFrames);
    fprintf(f, "  logsAppended = %lld\n", dLogs);
    fprintf(f, "  writeFailures= %lld\n", dFail);

    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (g_hOut != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(g_hOut, &csbi)) {
        fprintf(f, "  bufferSize   = %dx%d\n", csbi.dwSize.X, csbi.dwSize.Y);
        fprintf(f, "  srWindow     = (%d,%d)-(%d,%d)\n",
                csbi.srWindow.Left, csbi.srWindow.Top, csbi.srWindow.Right, csbi.srWindow.Bottom);
        fprintf(f, "  cursor       = (%d,%d)\n", csbi.dwCursorPosition.X, csbi.dwCursorPosition.Y);
        fprintf(f, "  attributes   = 0x%04X\n", csbi.wAttributes);
    }

    // Read the screen back so the rendered layout can be inspected offline.
    // The stdout handle is write-only, so open a read-capable CONOUT$ handle.
    if (g_isConsole) {
        HANDLE hRead = CreateFileA("CONOUT$", GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                   OPEN_EXISTING, 0, nullptr);
        if (hRead == INVALID_HANDLE_VALUE) hRead = g_hOut;
        int h = (dHeight > 0 && dHeight < 200) ? dHeight : 40;
        int w = (dWidth > 0 && dWidth < 500) ? dWidth : 120;
        fprintf(f, "  --- screen readback (%d rows x %d cols), handleOk=%d ---\n",
                h, w, (hRead != INVALID_HANDLE_VALUE) ? 1 : 0);
        for (int r = 0; r < h; ++r) {
            std::wstring line((size_t)w, L' ');
            DWORD got = 0;
            COORD c = { (SHORT)g_viewLeft, (SHORT)(g_viewTop + r) };
            if (!ReadConsoleOutputCharacterW(hRead, &line[0], (DWORD)w, c, &got)) {
                fprintf(f, "  (read failed at row %d, gle=%lu)\n", r, (unsigned long)GetLastError());
                break;
            }
            line.resize(got);
            char buf[2048];
            int n = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), (int)line.size(),
                                        buf, (int)sizeof(buf) - 1, nullptr, nullptr);
            if (n < 0) n = 0;
            buf[n] = 0;
            fprintf(f, "  R%02d|%s|\n", r, buf);
        }
        if (hRead != INVALID_HANDLE_VALUE && hRead != g_hOut) CloseHandle(hRead);
    }
    fclose(f);
#else
    (void)path;
#endif
}

} // namespace VectorConsole
