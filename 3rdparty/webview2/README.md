# WebView2 SDK header

`include/WebView2.h` from the Microsoft.Web.WebView2 NuGet package, version 1.0.4370.26,
unchanged; BSD 3-Clause style licence (`LICENSE`, the package's `LICENSE.txt`).

Only the header: the client's web views on Windows (`src/app/web_dialog_win.cpp`) find the
installed WebView2 Runtime themselves and create its environment through the runtime's own
client library, or through `WebView2Loader.dll` where one is next to `urdpc.exe`. Neither
the loader DLL nor its static library is part of the build.
