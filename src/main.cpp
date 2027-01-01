#include "common.h"
#include "overlay.h"
#include "profiles.h"
#include "studio.h"
#include "selftest.h"
#include "smoke.h"

#include <shellapi.h>
#include <winrt/base.h>

using namespace wgc_itm;

namespace {

int RunGuiApp() {
    winrt::init_apartment(winrt::apartment_type::single_threaded);
    int rc = 0;
    {
        auto shared = std::make_shared<AppSharedState>();
        shared->enableMaskIo = true; // only here and in isolated tests
        shared->maskAppFolderIo = true;
        shared->presetAppFolderIo = true;
        OverlayHost host(shared);
        if (!host.Init(true)) {
            rc = 1;
        } else {
            // Start from the user's saved Default. Missing: factory settings, silently. Malformed: factory
            // settings with the reason shown. Only the GUI does this, so tests never read local presets.
            if (ProfileStore::PresetExists(ProfileStore::DefaultPresetsDir(), L"Default")) {
                std::wstring err;
                host.LoadPreset(L"Default", err, false);
            }
            ControlStudio studio(shared);
            const bool studioStarted = studio.Start();

            HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (!timer) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
            // A tick source that cannot be armed leaves the show policy unmaintained: fail closed.
            auto armTimer = [&](DWORD ms) {
                if (!timer) return false;
                LARGE_INTEGER due{};
                due.QuadPart = -static_cast<LONGLONG>(ms) * 10000LL;
                if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) return true;
                shared->errorCount.fetch_add(1, std::memory_order_relaxed);
                return false;
            };
            const bool armed = armTimer(33);
            if (!timer) shared->errorCount.fetch_add(1, std::memory_order_relaxed);

            HANDLE waits[2] = { shared->stopEvent, timer };
            // Without a controller window or a tick source there is no safe way to run.
            bool quitting = !studioStarted || !timer || !armed;
            if (quitting) rc = 1;
            while (!quitting && !shared->stopFlag.load(std::memory_order_acquire)) {
                DWORD r = MsgWaitForMultipleObjectsEx(2, waits, 33, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                if (r == WAIT_OBJECT_0) break;
                if (r == WAIT_FAILED) {
                    shared->errorCount.fetch_add(1, std::memory_order_relaxed);
                    rc = 1;
                    break;
                }
                if (r == WAIT_OBJECT_0 + 1) {
                    host.Tick();
                    if (!armTimer((host.State() == OverlayState::Visible) ? 8u : 33u)) {
                        rc = 1;
                        break;
                    }
                } else if (r == WAIT_OBJECT_0 + 2) {
                    MSG msg{};
                    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                        if (msg.message == WM_QUIT) {
                            quitting = true;
                            break;
                        }
                        TranslateMessage(&msg);
                        DispatchMessageW(&msg);
                    }
                }
            }

            SafeCloseHandle(timer);
            // Hide and revoke show permission before any thread is joined, and publish stop so
            // Studio exits even if its HWND has not been published yet.
            host.RevokeShowPermission();
            shared->stopFlag.store(true, std::memory_order_release);
            if (shared->stopEvent) SetEvent(shared->stopEvent);
            studio.SignalStop();
            // [P1-3] Always join worker threads via message-pumping loop on Main thread.
            JoinWithMessagePump(studio.ThreadHandle(), INFINITE);
            host.Shutdown();
            if (shared->studioInitFailed.load(std::memory_order_acquire)) rc = 1;
        }
    }
    winrt::uninit_apartment();
    return rc;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 2;

    if (argc == 1) {
        LocalFree(argv);
        return RunGuiApp();
    }

    std::wstring arg1 = argv[1];
    if (argc == 2 && arg1 == L"--selftest") {
        LocalFree(argv);
        return RunSelfTest(false);
    }
    if (argc == 2 && arg1 == L"--selftest-fail-fixture") {
        LocalFree(argv);
        return RunSelfTest(true);
    }
    if (argc == 3 && arg1 == L"--smoke-ms") {
        wchar_t* endPtr = nullptr;
        unsigned long ms = wcstoul(argv[2], &endPtr, 10);
        bool valid = (argv[2][0] != L'\0' && endPtr && *endPtr == L'\0' && ms >= 1500ul && ms <= 30000ul);
        LocalFree(argv);
        if (!valid) {
            WriteStreamLine(STD_ERROR_HANDLE, "usage: WGC_HDR_ITM.exe [--selftest | --smoke-ms <1500..30000>]");
            return 2;
        }
        return RunSmokeTest(static_cast<uint32_t>(ms));
    }
    // Internal child mode: supervised reserved rect + parent PID + token are mandatory.
    if (arg1 == L"--smoke-helper") {
        SmokeHelperArgs parsed{};
        const bool valid = ParseSmokeHelperArgs(argc, argv, parsed);
        LocalFree(argv);
        if (!valid) return 2;
        return RunSmokeHelper();
    }

    LocalFree(argv);
    WriteStreamLine(STD_ERROR_HANDLE, "usage: WGC_HDR_ITM.exe [--selftest | --smoke-ms <1500..30000>]");
    return 2;
}
