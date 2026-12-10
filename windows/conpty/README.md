# Bundled ConPTY

`x64/conpty.dll` and `x64/OpenConsole.exe` are copied unchanged from the NuGet
package `Microsoft.Windows.Console.ConPTY` 1.25.261109001
(`runtimes/win-x64/native/` and `build/native/runtimes/x64/`). Both are signed
by Microsoft and distributed under the MIT license (`LICENSE` beside this file).

`src/flutter_pty_win.c` loads them when both sit next to the plugin DLL, and
uses the pseudo console built into Windows otherwise.
