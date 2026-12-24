#include "../Logger/Logger.hpp"
#include "../Functions/Functions.hpp"
#include "../Http/Http.hpp"
#include "../Network/Network.hpp"

#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>
#include <thread>

namespace {

/* Ctrl+C and window close: the certificate trust and the hosts
   block must not outlive the process, so tear them down before Windows takes
   the process away. HttpManager::Cleanup() is idempotent, so this is safe even
   when the normal atexit path already ran. */
BOOL WINAPI ConsoleShutdownHandler(DWORD signal) {
    switch (signal) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            Http.Cleanup();
            return TRUE;
        default:
            return FALSE;
    }
}

/* @important: Windows does not send CTRL_LOGOFF/CTRL_SHUTDOWN to a console
   program that has user32.dll loaded (documented for SetConsoleCtrlHandler).
   The handler above therefore never ran when the PC was shut down with the
   proxy open, and the hosts block stayed: the game could no longer connect
   without the proxy. A hidden window does get the message. */
LRESULT CALLBACK ShutdownWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_QUERYENDSESSION) return TRUE;
    if (message == WM_ENDSESSION) {
        if (wParam) Http.Cleanup();
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

void ShutdownWindowThread() {
    WNDCLASSW wc{};
    wc.lpfnWndProc = ShutdownWindowProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"CanopyProxyShutdown";
    /* a normal (never shown) window: message-only windows get no broadcasts */
    if (!RegisterClassW(&wc) ||
        !CreateWindowExW(0, wc.lpszClassName, L"Canopy Proxy", WS_OVERLAPPED, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr)) {
        LOG_WARN("Could not create the shutdown window (Win32 error {})", GetLastError());
        return;
    }
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
}

/* One proxy at a time: a second one would remove the hosts block and the
   certificate the first one is using. Released by Windows when we die. */
bool AcquireInstance(DWORD waitMs) {
    static HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\CanopyProxyInstance");
    if (!mutex) return true;
    const DWORD r = WaitForSingleObject(mutex, waitMs);
    return r == WAIT_OBJECT_0 || r == WAIT_ABANDONED;
}

/* Second, hidden copy of the proxy: waits for the first to end and cleans up
   if it was killed (Task Manager) or crashed. Does nothing after a normal
   exit, because then there is nothing left to remove. */
constexpr const wchar_t* kWatchArg = L"--watch";

void StartWatchdog() {
    wchar_t self[MAX_PATH * 2];
    const DWORD len = GetModuleFileNameW(nullptr, self, MAX_PATH * 2);
    if (len == 0 || len >= MAX_PATH * 2) return;
    std::wstring cmd = L"\"" + std::wstring(self, len) + L"\" " + kWatchArg + L" " + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(self, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        LOG_WARN("Could not start the watchdog (Win32 error {})", GetLastError());
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
}

int WatchdogMain(DWORD pid) {
    if (HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, pid)) {
        WaitForSingleObject(parent, INFINITE);
        CloseHandle(parent);
    }
    /* a proxy that was started again meanwhile cleans up by itself */
    if (AcquireInstance(0)) HttpManager::CleanupAfterCrash();
    return EXIT_SUCCESS;
}

}  // namespace

auto wmain(int argc, wchar_t** argv) -> int {
    if (argc == 3 && std::wcscmp(argv[1], kWatchArg) == 0)
        return System::IsTrueAdmin() ? WatchdogMain(std::wcstoul(argv[2], nullptr, 10)) : EXIT_FAILURE;

    SetConsoleTitleW(L"Canopy Proxy");
    SetConsoleOutputCP(CP_UTF8);
    if (!System::IsTrueAdmin() && !System::RelaunchAsAdmin()) {
        std::puts("The proxy needs administrator rights. Right-click it and choose \"Run as administrator\".");
        std::puts("Press Enter to close.");
        (void)std::getchar();
        return EXIT_FAILURE;
    }
    if (!AcquireInstance(5000)) {
        std::puts("Canopy Proxy is already running. Close the other window first.");
        std::puts("Press Enter to close.");
        (void)std::getchar();
        return EXIT_FAILURE;
    }
    System::EnableDebugPrivilege();
    
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    SetProcessPriorityBoost(GetCurrentProcess(), TRUE);

    if (enet_initialize() != 0) {
        std::puts("The network could not be started. Restart your PC and try again.");
        (void)std::getchar();
        return -1;
    }
    atexit(enet_deinitialize);

    if (System::findProcess(L"Growtopia.exe")) {
        System::endProcess(L"Growtopia.exe");
        Sleep(1500);
    }

    atexit([] {
        Http.Cleanup();
    });

    SetConsoleCtrlHandler(ConsoleShutdownHandler, TRUE);

    FastLog::Logger::instance().start();
    FastLog::Logger::set_thread_name("MAIN");

    LOG_USER("Canopy Proxy is starting...");
    LOG_WARN("Setting up all threads");

    std::thread(ShutdownWindowThread).detach();
    StartWatchdog();

    std::thread http_thread(&HttpManager::Injector, &Http);
    std::thread network_thread(&NetworkManager::Injector, &Network);

    HANDLE hHttp = (HANDLE)http_thread.native_handle();
    HANDLE hNetwork = (HANDLE)network_thread.native_handle();

    SetThreadPriority(hHttp, THREAD_PRIORITY_BELOW_NORMAL);
    SetThreadPriority(hNetwork, THREAD_PRIORITY_TIME_CRITICAL);
    SetThreadAffinityMask(hNetwork, 1 << 2);

    http_thread.join();
    network_thread.join();
    
    LOG_WARN("All threads finished");

    FastLog::Logger::instance().stop();

    return EXIT_SUCCESS;
}