#pragma once
//  PluginManager —— 插件生命周期与热重载（C++ 实现）
//  真身：部署侧 `source/init.py` 的「插件管理」与「文件监视」两段
//  ⚠ 三处易错契约（改动前先读真身）：
// （完整说明见 _comment_backup 同名文件）

#include <algorithm>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

//  纯逻辑层（无 Python / 无文件系统 / 可独立编译对照）
namespace PluginLogic {

namespace detail {

// 真身 `str.endswith(suffix)`（Python 语义：短于后缀返回 False，不做下界外的特判）
inline bool EndsWith(const std::string& s, const char* suffix) {
    const size_t n = std::strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

} // namespace detail

// 真身 `os.path.relpath(fp, SCRIPTS_DIR).replace('\\','/')` 的等价。
// IO 层的 os.walk 等价物保证 fp 一定落在 base 之下，因此只需裁前缀；
// 退化情形（不在其下）原样返回，不伪造 '../' 形式 —— 该分支在真身里也不可能进入。
//
// ⚠ 尾部斜杠必须归一：`os.path.relpath('.../x.mcp/', '.../scripts')` 给出 'x.mcp'，
//   不归一会让 'x.mcp/' 落入「既非 .py 也非 .mcp」的兜底分支，与真身分歧。
// 公开（不是 detail）：真身 `_file_to_plugin` 收的是**绝对路径**，对照实验需要
// 用它把绝对路径折算成 rel 后再喂给 FileToPlugin，两边口径才能一致。
inline std::string RelPath(const std::string& base_in, const std::string& path_in) {
    std::string base = base_in;
    std::string path = path_in;
    for (size_t i = 0; i < base.size(); ++i) if (base[i] == '\\') base[i] = '/';
    for (size_t i = 0; i < path.size(); ++i) if (path[i] == '\\') path[i] = '/';
    while (base.size() > 1 && base[base.size() - 1] == '/') base.erase(base.size() - 1);
    if (path.size() > base.size() &&
        path.compare(0, base.size(), base) == 0 &&
        path[base.size()] == '/') {
        std::string rel = path.substr(base.size() + 1);
        while (rel.size() > 1 && rel[rel.size() - 1] == '/') rel.erase(rel.size() - 1);
        return rel;
    }
    return path;
}

// 真身 `_file_to_plugin(filepath)` 的核心：把插件目录下某个文件的
// 「相对 SCRIPTS_DIR、且 '\\' 已归一为 '/'」的路径换算成插件名。
//   'pkg/a.py'  -> 'pkg'     （含 '/' ⇒ 取首段）
//   'a.py'      -> 'a'
//   'a.mcp'     -> 'a'
//   'a.txt'     -> ''        （真身返回 None，调用方按 falsy 处理）
//   '.py'       -> ''        （真身会给出 ''，同样是 falsy，这里归一为 ''）
inline std::string FileToPlugin(const std::string& rel) {
    // 真身顺序不可换：先查 '/'，再查后缀。
    const std::string::size_type slash = rel.find('/');
    if (slash != std::string::npos) return rel.substr(0, slash);
    if (detail::EndsWith(rel, ".py")) return rel.substr(0, rel.size() - 3);
    if (detail::EndsWith(rel, ".mcp")) return rel.substr(0, rel.size() - 4);
    return std::string();
}

// 一条变更明细：要被重载的插件名，以及该插件下**具体哪些文件**动了。
//
// 为什么带文件表：整包 import 是 Python 侧唯一可靠的重载手段（sys.modules 里
// 的子模块必须整张摘掉重导，见 PluginManager.cpp PurgePluginModules），所以
// 「只重载改动的文件」在编译侧的落点是：**只重载发生了改动的那几个插件**，
// 且把改动文件精确记进日志/回调，免得上层为一个文件去付整轮 import 的代价。
struct ChangedPlugin {
    std::string name;                 // 插件名（= scripts 下首段目录名）
    std::vector<std::string> files;   // 触发本次重载的相对路径（保序去重）
};

// 真身 `_scan_changes` 的**逐文件**判定核心（带文件明细）。
//   scripts_dir —— 真身 `SCRIPTS_DIR`（用于把绝对路径折算成相对路径）
//   files       —— 本轮扫描到的 (绝对路径, mtime) 列表（顺序不影响判定结果）
//   known       —— 跨轮次的 mtime 表，**就地更新**（真身 `_file_mtimes`）
//   loaded      —— 当前已加载插件名集合
// 返回本轮判定为「已变更 **且** 属于已加载插件」的插件，按 files 中的
// **首次出现序**去重（集合语义与真身一致，顺序确定便于断言）。
inline std::vector<ChangedPlugin> DiffChangedDetailed(
    const std::string& scripts_dir,
    const std::vector<std::pair<std::string, long long> >& files,
    std::map<std::string, long long>& known,
    const std::set<std::string>& loaded)
{
    std::vector<ChangedPlugin> changed;
    std::map<std::string, size_t> slot;      // 插件名 -> 在 changed 中的下标
    for (size_t i = 0; i < files.size(); ++i) {
        const std::string& abs_path = files[i].first;
        const long long mt = files[i].second;
        const std::map<std::string, long long>::const_iterator it = known.find(abs_path);
        // 真身：`old = _file_mtimes.get(fp)` / `if old is not None and mt != old`
        // ⇒ 首次扫描只填表、**永不**报变更。
        // ⚠ 「键存在」才是真身的 `old is not None`；mtime 取不到时写入的 0
        //    同样算「已记录」，不得当作 None 处理。
        if (it != known.end() && it->second != mt) {
            const std::string rel = RelPath(scripts_dir, abs_path);
            const std::string name = FileToPlugin(rel);
            if (!name.empty() && loaded.find(name) != loaded.end()) {
                const std::map<std::string, size_t>::iterator s = slot.find(name);
                if (s == slot.end()) {
                    ChangedPlugin cp;
                    cp.name = name;
                    cp.files.push_back(rel);
                    slot[name] = changed.size();
                    changed.push_back(cp);
                } else {
                    changed[s->second].files.push_back(rel);
                }
            }
        }
        known[abs_path] = mt;
    }
    return changed;
}

// ---------------------------------------------------------------------------
// 重载节流（单个插件 10 秒内最多重载一次）。
// 必须「延迟」而非「丢弃」：DiffChangedDetailed 每轮无条件把 mtime 写回，若只是跳过
// ReloadPlugin，窗口内的改动就永久消失 ⇒ 记进 pending，窗口到期统一补一次。
// 按插件名分别计时：一次保存常连带改多个文件，全局节流会吞掉别人的改动。
// 节流只在监视器里生效；ReloadAllPlugins / --do_main reload / 显式指令必须立即生效。
const long long kReloadMinIntervalMs = 10000;

struct ReloadThrottleState {
    bool hasReloaded = false;              // false = 首次变更立即执行，不等窗口
    long long lastMs = 0;                  // 上次重载**完成**时刻（从完成算，间隔不缩水）
    bool pending = false;                  // 窗口内被推迟的改动仍待重载
    bool deferLogged = false;              // 「已推迟」只记一次，避免 1.5s 轮询刷屏
    std::vector<std::string> pendingFiles; // 保序去重的相对路径（日志用）
};

struct DueReload {
    std::string name;
    std::vector<std::string> files;
};

struct ReloadPlan {
    std::vector<DueReload> due;             // 本轮应当执行的重载
    std::vector<std::string> newlyDeferred; // 本轮刚进入推迟状态（调用方打日志）
};

// 本轮裁决：并入变更 -> 剔除已卸载插件 -> 按窗口挑出该执行的。
// 就地更新 tbl；lastMs 只由 MarkReloadDone 推进，避免「计划了但没跑完」也算数。
inline ReloadPlan PlanReloads(
    std::map<std::string, ReloadThrottleState>& tbl,
    const std::vector<ChangedPlugin>& changed,
    const std::set<std::string>& loaded,
    long long nowMs)
{
    ReloadPlan plan;

    // (1) 本轮变更并入待重载表（保序去重）
    for (size_t i = 0; i < changed.size(); ++i) {
        ReloadThrottleState& st = tbl[changed[i].name];
        for (size_t f = 0; f < changed[i].files.size(); ++f) {
            const std::string& rel = changed[i].files[f];
            if (std::find(st.pendingFiles.begin(), st.pendingFiles.end(), rel)
                == st.pendingFiles.end())
                st.pendingFiles.push_back(rel);
        }
        st.pending = true;
    }

    // (2) 逐个裁决
    for (std::map<std::string, ReloadThrottleState>::iterator it = tbl.begin();
         it != tbl.end();) {
        if (!it->second.pending) { ++it; continue; }
        if (loaded.find(it->first) == loaded.end()) {   // 已卸载：待重载作废
            tbl.erase(it++);
            continue;
        }
        const long long since = nowMs - it->second.lastMs;
        if (it->second.hasReloaded && since < kReloadMinIntervalMs) {
            if (!it->second.deferLogged) {
                it->second.deferLogged = true;
                plan.newlyDeferred.push_back(it->first);
            }
            ++it;
            continue;
        }
        DueReload d;
        d.name = it->first;
        d.files = it->second.pendingFiles;
        plan.due.push_back(d);
        ++it;
    }
    return plan;
}

// 一次重载结束后推进窗口起点。成功失败都推进：失败后每 1.5s 重撞同一个错误
// 只会刷屏；窗口内再来新改动 -> pending 重新置真，到期后自然再补一次。
inline void MarkReloadDone(
    std::map<std::string, ReloadThrottleState>& tbl,
    const std::string& name,
    long long nowMs)
{
    const std::map<std::string, ReloadThrottleState>::iterator it = tbl.find(name);
    if (it == tbl.end()) return;
    it->second.hasReloaded = true;
    it->second.lastMs = nowMs;
    it->second.pending = false;
    it->second.deferLogged = false;
    it->second.pendingFiles.clear();
}
// 只要插件名的薄壳（对照实验 / 旧调用点用；判定逻辑只有一份）。
inline std::vector<std::string> DiffChanged(
    const std::string& scripts_dir,
    const std::vector<std::pair<std::string, long long> >& files,
    std::map<std::string, long long>& known,
    const std::set<std::string>& loaded)
{
    const std::vector<ChangedPlugin> detail =
        DiffChangedDetailed(scripts_dir, files, known, loaded);
    std::vector<std::string> names;
    names.reserve(detail.size());
    for (size_t i = 0; i < detail.size(); ++i) names.push_back(detail[i].name);
    return names;
}

// 真身 `sorted(os.listdir(SCRIPTS_DIR))`。Python3 的 str 比较是**码点序**，
// 对 UTF-8 字符串即**字节序**（UTF-8 保持码点序）。这里显式按 unsigned char
// 比较，规避 MSVC / glibc 对 `char` 符号性的实现差异。
inline void SortNames(std::vector<std::string>& names) {
    std::sort(names.begin(), names.end(),
              [](const std::string& a, const std::string& b) {
                  return std::lexicographical_compare(
                      a.begin(), a.end(), b.begin(), b.end(),
                      [](char x, char y) {
                          return static_cast<unsigned char>(x) <
                                 static_cast<unsigned char>(y);
                      });
              });
}

// 真身 `_scan_changes` 只关心这两类后缀。
inline bool IsWatchedFile(const std::string& filename) {
    return detail::EndsWith(filename, ".py") || detail::EndsWith(filename, ".mcp");
}

// 真身 `load_all_plugins` 的 MCP 形态判定：`item.endswith('.mcp')`
inline bool IsMcpEntry(const std::string& item) {
    return detail::EndsWith(item, ".mcp");
}

// 真身 `load_plugin(item[:-4], True, item_path)` 的名字裁剪
inline std::string StripMcpSuffix(const std::string& item) {
    return item.size() >= 4 ? item.substr(0, item.size() - 4) : std::string();
}

// 真身目录形态判定所需的**相对路径拼接**：`<item>/<item>/__init__.py`。
// 只拼路径，存在性由 IO 层判定（逻辑层不碰文件系统）。
inline std::string DirPluginInnerInit(const std::string& item) {
    return item + "/" + item + "/__init__.py";
}

} // namespace PluginLogic

//  IO 薄壳（CPython C API + 文件系统），实现在 Core/PluginManager.cpp
namespace PluginManager {

// 真身 `SCRIPTS_DIR = os.path.abspath('./scripts')`。
// 本工程口径：`Params::plugin_dir` 非空则用它（`--PluginDir` 指定），否则 './scripts'；
// 再取绝对路径。与 PythonRuntime::startUp 同步给 `VECTOR_PLUGIN_DIR` 的口径**必须一致**。
std::string ScriptsDir();

// 真身 `_loaded_plugins`（有序，`load_plugin` 追加、`unload_plugin` 移除）。
const std::vector<std::string>& LoadedPlugins();
bool IsLoaded(const std::string& name);

// 真身 `load_plugin(name, is_mcp, mcp_path)`。
//   is_mcp —— True 走 `fop.new_mcp(mcp_path)`；False 走 sys.path + redirect.py + import
// 返回值 = 真身语义（成功 True / 失败 False）。**必须已持有 GIL**。
bool LoadPlugin(const std::string& name, bool is_mcp, const std::string& mcp_path);

// 真身 `unload_plugin(name)`：on_uninit → 按 __module__ 精准注销 → 移出表 → del sys.modules。
bool UnloadPlugin(const std::string& name);

// 真身 `load_all_plugins()`：按 `engine.get_mcp_load_config()` 二选一形态枚举。
bool LoadAllPlugins();

// 异步加载：后台线程执行 load_all_plugins -> start_watch -> onLoaded，
// 让 onStartGame（收包线程）不再被插件 import / 依赖安装阻塞。
// 重复调用只生效一次；返回 false 表示已有加载线程在跑。
bool LoadAllPluginsAsync(std::function<void()> onLoaded);

//  断线停机：先通知，3 秒后强制终止残留线程
//  为什么需要「强制」：
//    断线后宿主进程仍在、解释器仍在，这些线程会一直空转，甚至持续重试发指令，
// （完整说明见 _comment_backup 同名文件）
void NotifyAndForceStopPlugins(const std::string& reason);

// 记录当前 Python 线程 id 作为基线。LoadAllPlugins 之前调用一次，
// 之后 ForceStop 只对基线之外（= 插件创建的）线程动手。
void SnapshotPluginThreadBaseline();

// 真身 `reload_plugin(name)`：仅对**已加载**插件生效；同样先 uninit + 精准注销。
bool ReloadPlugin(const std::string& name);

// 真身 `reload_all_plugins()`：ModEventUnInit → cleanup_user → clear_all_user_protocol_event
// → 逐个 reload → ModEventStartUp。
bool ReloadAllPlugins();

// 真身 `start_watch()` / `stop_watch()`：C++ 线程 + 1.5s 轮询。
// 幂等：重复 start 不产生第二个线程（真身用 `_watching` 守卫）。
void StartWatch();
void StopWatch();
bool IsWatching();

} // namespace PluginManager
