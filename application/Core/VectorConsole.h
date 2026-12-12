#pragma once
// VectorConsole - Windows console output layer for VectorUI.
//

#include <string>

namespace VectorConsole {

// --- output setup (always on) ----------------------------------------------
bool SetupOutput();      // UTF-8 code page + ENABLE_VIRTUAL_TERMINAL_PROCESSING
void RestoreOutput();    // restores the previous code page and mode

// --- two-region TUI --------------------------------------------------------
// mouseScroll: opt into capturing the mouse for wheel scrolling. Off by default
// because capturing the mouse disables the console's own drag-select + copy.
bool Init(int uiRows, bool mouseScroll = false);
void Shutdown();
bool Active();           // true when the TUI owns the console
bool IsConsole();        // true when stdout is a real console

void SetUiRows(int rows);
int  UiRows();
int  LogRows();

// Draws one header frame. `ansiFrame` is the same escape-coded string that the
// file/fallback path writes, so the drawing code is shared.
void Present(const std::string& ansiFrame);

// Log pane.
void AppendLog(const std::string& utf8Line);
void ScrollLog(int deltaLines);
int  LogScrollOffset();

// --- logger integration ----------------------------------------------------
void InstallLoggerSink();
void RemoveLoggerSink();
bool LoggerSinkInstalled();

// --- diagnostics -----------------------------------------------------------
// Writes the real console state (is-console flag, window vs buffer geometry,
// viewport offset, region sizes, counters) to a text file. Used to debug
// layout problems on machines where the UI cannot be observed directly.
void DumpDiagnostics(const std::string& path);

} // namespace VectorConsole
