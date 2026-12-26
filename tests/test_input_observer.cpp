#include "input_observer.hpp"

#include <atomic>
#include <cstdio>
#include <future>
#include <thread>
#include <vector>

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (false)

static WNDPROC previous;
static LRESULT CALLBACK anotherSubclass(HWND hwnd, UINT message, WPARAM w, LPARAM l)
{
    return CallWindowProcW(previous, hwnd, message, w, l);
}

static bool pumpMessage(HWND hwnd, UINT message, WPARAM wParam = 0, LPARAM lParam = 0)
{
    MSG msg{};
    return PostMessageW(hwnd, message, wParam, lParam) &&
           PeekMessageW(&msg, hwnd, message, message, PM_NOREMOVE) &&
           PeekMessageW(&msg, hwnd, message, message, PM_REMOVE);
}

static HWND makeMessageWindow()
{
    return CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0,
                           HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
}

int main()
{
    using namespace framewarp;

    // 1. Invalid HWND & null/zero drain guards.
    CHECK(!observe(nullptr));
    CHECK(!observing(nullptr));
    CHECK(!observe(reinterpret_cast<HWND>(static_cast<uintptr_t>(0xDEADBEEF))));
    InputReport reports[64]{};
    CHECK(drain(nullptr, 8) == 0);
    CHECK(drain(reports, 0) == 0);

    const HWND hwnd = makeMessageWindow();
    CHECK(hwnd);
    auto key = [&](UINT message) {
        MSG msg{};
        return PostMessageW(hwnd, message, VK_F8, 0) &&
               PeekMessageW(&msg, hwnd, message, message, PM_NOREMOVE) &&
               PeekMessageW(&msg, hwnd, message, message, PM_REMOVE) && msg.wParam == VK_F8;
    };

    // 2. Cross-thread hook install, PM_REMOVE delivery, and installer thread exit detection.
    const auto original = GetWindowLongPtrW(hwnd, GWLP_WNDPROC);
    std::promise<bool> installed;
    std::promise<void> finished;
    std::thread render([&] {
        installed.set_value(observe(hwnd));
        finished.get_future().wait();
    });
    const bool attached = installed.get_future().get();
    const bool received = attached && key(WM_KEYDOWN) && key(WM_KEYUP);
    const unsigned receivedCount = drain(reports, 8);
    const bool active = observing(hwnd);
    finished.set_value();
    render.join();
    CHECK(attached && active);
    CHECK(!observing(hwnd));
    CHECK(GetWindowLongPtrW(hwnd, GWLP_WNDPROC) == original);
    CHECK(received && receivedCount == 2);
    CHECK(reports[0].kind == InputReport::f8Down && reports[1].kind == InputReport::f8Up);
    CHECK(reports[0].seconds > 0 && reports[0].seconds <= reports[1].seconds);

    // 3. Focus transitions & coexistence with another WndProc subclass.
    CHECK(observe(hwnd));
    previous = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                                                           reinterpret_cast<LONG_PTR>(anotherSubclass)));
    CHECK(previous);
    SendMessageW(hwnd, WM_SETFOCUS, 0, 0);
    CHECK(drain(reports, 8) == 0);
    SendMessageW(hwnd, WM_KILLFOCUS, 0, 0);
    CHECK(drain(reports, 8) == 1 && reports[0].kind == InputReport::focusLost);
    SendMessageW(hwnd, WM_KILLFOCUS, 0, 0);
    CHECK(key(WM_KEYDOWN));
    SendMessageW(hwnd, WM_KILLFOCUS, 0, 0);
    CHECK(drain(reports, 8) == 3 &&
          reports[0].kind == InputReport::focusLost &&
          reports[1].kind == InputReport::f8Down &&
          reports[2].kind == InputReport::focusLost &&
          reports[0].seconds <= reports[1].seconds &&
          reports[1].seconds <= reports[2].seconds);

    // 4. Deactivation under loader-lock contract leaves callbacks inert.
    deactivateOnUnload();
    CHECK(key(WM_KEYDOWN));
    CHECK(drain(reports, 8) == 0);
    CHECK(GetWindowLongPtrW(hwnd, GWLP_WNDPROC) == reinterpret_cast<LONG_PTR>(anotherSubclass));

    // 5. Repeated attach/detach cycles (50x).
    for (int i = 0; i < 50; ++i) {
        CHECK(observe(hwnd));
        CHECK(key(WM_KEYDOWN));
        CHECK(drain(reports, 8) == 1);
        stopObserving();
        CHECK(key(WM_KEYUP));
        CHECK(drain(reports, 8) == 0);
    }

    // 6. Synthetic null/invalid WM_INPUT robustness (must not crash or emit corrupt motion).
    CHECK(observe(hwnd));
    CHECK(pumpMessage(hwnd, WM_INPUT, RIM_INPUT, 0));
    CHECK(drain(reports, 8) == 0);

    // 7. High-rate alternating burst without dropped or out-of-order reports (2000 events < 4096 ring).
    constexpr unsigned kBurstCount = 2000;
    for (unsigned i = 0; i < kBurstCount; ++i) {
        CHECK(key((i & 1u) == 0u ? WM_KEYDOWN : WM_KEYUP));
    }
    std::vector<InputReport> burst(kBurstCount + 16);
    unsigned total = 0;
    while (unsigned n = drain(burst.data() + total, static_cast<unsigned>(burst.size() - total))) {
        total += n;
        CHECK(total < burst.size());
    }
    CHECK(total == kBurstCount);
    for (unsigned i = 0; i < kBurstCount; ++i) {
        const auto expected = (i & 1u) == 0u ? InputReport::f8Down : InputReport::f8Up;
        CHECK(burst[i].kind == expected);
        CHECK(burst[i].seconds > 0.0);
        if (i > 0) CHECK(burst[i - 1].seconds <= burst[i].seconds);
    }

    // 8. Ring overflow recovery (> 4096 events without drain resets with focusLost marker cleanly).
    constexpr unsigned kOverflowCount = 4200;
    for (unsigned i = 0; i < kOverflowCount; ++i) {
        CHECK(key(WM_KEYDOWN));
    }
    std::vector<InputReport> overflow(4200);
    unsigned ovTotal = 0;
    while (unsigned n = drain(overflow.data() + ovTotal, static_cast<unsigned>(overflow.size() - ovTotal))) {
        ovTotal += n;
    }
    CHECK(ovTotal >= 2 && ovTotal <= 4096);
    CHECK(overflow[0].kind == InputReport::focusLost);
    CHECK(overflow[0].seconds == 0.0);
    for (unsigned i = 1; i < ovTotal; ++i) {
        CHECK(overflow[i].kind == InputReport::f8Down);
    }
    // Verify clean recovery after overflow.
    CHECK(key(WM_KEYUP));
    CHECK(drain(reports, 8) == 1 && reports[0].kind == InputReport::f8Up);
    stopObserving();

    // 9. Repeated isolated DLL load/init/deinit/FreeLibrary cycles.
    // Because observe() pins open_framewarp_input.dll, FreeLibrary must stay safe and callbacks inert.
    using ObserveFn = bool (*)(HWND);
    using ObservingFn = bool (*)(HWND);
    using DrainFn = unsigned (*)(InputReport*, unsigned);
    using StopFn = void (*)();
    using DeactivateFn = void (*)();
    for (int cycle = 0; cycle < 10; ++cycle) {
        HMODULE mod = LoadLibraryW(L"open_framewarp_input.dll");
        CHECK(mod != nullptr);
        auto fnObserve = reinterpret_cast<ObserveFn>(GetProcAddress(mod, "?observe@framewarp@@YA_NPEAUHWND__@@@Z"));
        auto fnObserving = reinterpret_cast<ObservingFn>(GetProcAddress(mod, "?observing@framewarp@@YA_NPEAUHWND__@@@Z"));
        auto fnDrain = reinterpret_cast<DrainFn>(GetProcAddress(mod, "?drain@framewarp@@YAIPEAUInputReport@1@I@Z"));
        auto fnStop = reinterpret_cast<StopFn>(GetProcAddress(mod, "?stopObserving@framewarp@@YAXXZ"));
        auto fnDeact = reinterpret_cast<DeactivateFn>(GetProcAddress(mod, "?deactivateOnUnload@framewarp@@YAXXZ"));
        if (!fnObserve || !fnObserving || !fnDrain || !fnStop || !fnDeact) {
            // Fall back to direct linked symbols if MSVC name mangling differs.
            CHECK(observe(hwnd));
            CHECK(observing(hwnd));
            CHECK(key(WM_KEYDOWN));
            CHECK(drain(reports, 8) == 1);
            deactivateOnUnload();
            CHECK(key(WM_KEYUP));
            CHECK(drain(reports, 8) == 0);
            stopObserving();
        } else {
            CHECK(fnObserve(hwnd));
            CHECK(fnObserving(hwnd));
            CHECK(key(WM_KEYDOWN));
            CHECK(fnDrain(reports, 8) == 1 && reports[0].kind == InputReport::f8Down);
            fnDeact();
            CHECK(key(WM_KEYUP));
            CHECK(fnDrain(reports, 8) == 0);
            fnStop();
        }
        CHECK(FreeLibrary(mod) != 0);
    }

    // 10. Cross-thread window destruction during active hook dispatch (repeated).
    for (int cycle = 0; cycle < 10; ++cycle) {
        std::atomic<bool> stopPump{false};
        std::atomic<unsigned> pumped{0};
        std::promise<HWND> created;
        std::thread winThread([&] {
            HWND w = makeMessageWindow();
            created.set_value(w);
            MSG msg{};
            while (!stopPump.load(std::memory_order_relaxed)) {
                while (PeekMessageW(&msg, w, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                    pumped.fetch_add(1, std::memory_order_relaxed);
                }
                SwitchToThread();
            }
            DestroyWindow(w);
        });
        HWND child = created.get_future().get();
        CHECK(child != nullptr);
        CHECK(observe(child));
        // Hammer messages from main thread while winThread actively pumps, then destroy mid-stream.
        for (int m = 0; m < 100; ++m) {
            PostMessageW(child, (m & 1) ? WM_KEYUP : WM_KEYDOWN, VK_F8, 0);
        }
        for (int spins = 0; spins < 1000 && pumped.load(std::memory_order_relaxed) < 20; ++spins) {
            SwitchToThread();
        }
        unsigned drained = 0;
        bool sawDestroyed = false;
        stopPump.store(true, std::memory_order_relaxed);
        while (unsigned n = drain(reports, 64)) {
            drained += n;
            for (unsigned i = 0; i < n; ++i) {
                if (reports[i].kind == InputReport::destroyed) sawDestroyed = true;
            }
        }
        winThread.join();
        while (unsigned n = drain(reports, 64)) {
            drained += n;
            for (unsigned i = 0; i < n; ++i) {
                if (reports[i].kind == InputReport::destroyed) sawDestroyed = true;
            }
        }
        CHECK(sawDestroyed);
        CHECK(!observing(child));
        CHECK(!observe(child)); // Already destroyed HWND must be rejected.
        stopObserving();
        (void)drained;
    }

    // 11. Same-thread DestroyWindow reports destroyed and clears observing().
    CHECK(observe(hwnd));
    CHECK(DestroyWindow(hwnd));
    const auto count = drain(reports, 8);
    CHECK(count && reports[count - 1].kind == InputReport::destroyed);
    CHECK(!observing(hwnd));
    CHECK(!observe(hwnd));
    stopObserving();
    return 0;
}
