#include "../Logger/Logger.hpp"
#include "../Functions/Functions.hpp"
#include "../Http/Http.hpp"
#include "../Network/Network.hpp"

#include <cstdio>
#include <cstdlib>
#include <thread>

namespace {

/* Ctrl+C, window close, logoff, shutdown: the certificate trust and the hosts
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

}  // namespace

auto main() -> int {
    SetConsoleTitleW(L"Canopy Proxy");
    SetConsoleOutputCP(CP_UTF8);
    if (!System::IsTrueAdmin() && !System::RelaunchAsAdmin()) {
        std::puts("The proxy needs administrator rights. Right-click it and choose \"Run as administrator\".");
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