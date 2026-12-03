// SPDX-License-Identifier: GPL-3.0-or-later
// Runs a Windows GUI test where no window can be seen and no focus is taken: on a
// desktop of its own ("urdpc-test") in the current interactive session.
// WebView2 makes no web view in a service's session (session 0, as an ssh
// login); run this one from the user's session instead, e.g. through a
// one-off scheduled task created with schtasks /IT, started with schtasks /Run.
//   hidden_desktop.exe OUTFILE COMMAND-LINE...
// Output and error of the command go to OUTFILE, then "exit N"; after 90 s
// "TIMED OUT" and the whole process tree is ended. Not built by the project:
//   cl /EHsc /O2 hidden_desktop.cpp user32.lib
#include <windows.h>
#include <cstdio>
#include <string>
int wmain(int argc, wchar_t** argv)
{
    if (argc < 3) return 2;
    HDESK d = CreateDesktopW(L"urdpc-test", nullptr, nullptr, 0, GENERIC_ALL, nullptr);
    if (!d) return 3;
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE out = CreateFileW(argv[1], GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, 0, nullptr);
    if (out == INVALID_HANDLE_VALUE) return 4;
    std::wstring cmd;
    for (int i = 2; i < argc; i++) { if (i > 2) cmd += L" "; cmd += L"\""; cmd += argv[i]; cmd += L"\""; }
    STARTUPINFOW si{}; si.cb = sizeof si; si.lpDesktop = const_cast<wchar_t*>(L"WinSta0\\urdpc-test");
    si.dwFlags = STARTF_USESTDHANDLES; si.hStdOutput = si.hStdError = out; si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    // the whole tree in a job: killed at the time-out
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi)) return 5;
    AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    if (WaitForSingleObject(pi.hProcess, 90000) == WAIT_TIMEOUT) {
        const char t[] = "TIMED OUT\n"; DWORD tw = 0; WriteFile(out, t, sizeof t - 1, &tw, nullptr);
        TerminateJobObject(job, 1);
        WaitForSingleObject(pi.hProcess, 10000);
    }
    DWORD code = 0; GetExitCodeProcess(pi.hProcess, &code);
    char b[32]; DWORD w = 0; int n = std::snprintf(b, sizeof b, "exit %lu\n", code);
    WriteFile(out, b, n, &w, nullptr);
    CloseHandle(out); CloseHandle(job); CloseDesktop(d);
    return 0;
}
