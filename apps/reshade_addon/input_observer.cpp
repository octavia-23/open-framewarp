#include "input_observer.hpp"

#include <atomic>

namespace framewarp {
namespace {

// A callback already dispatched by USER32 can run after unhook. Only this
// small module remains mapped. It never holds code or data pointers into
// the add-on, and no game WndProc is replaced.
std::atomic<HWND> target{};
std::atomic<uint64_t> generation{};
HHOOK messages{}, lifecycle{};
HANDLE installer{};
SRWLOCK lock = SRWLOCK_INIT;
constexpr unsigned capacity = 4096;
InputReport ring[capacity]{};
unsigned head{}, count{};

double qpcSeconds()
{
    static const double invFrequency = [] {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        return frequency.QuadPart > 0 ? 1.0 / static_cast<double>(frequency.QuadPart) : 0.0;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) * invFrequency;
}

void publish(HWND window, uint64_t epoch, InputReport::Kind kind, LONG dx = 0, LONG dy = 0)
{
    const double seconds = qpcSeconds();
    AcquireSRWLockExclusive(&lock);
    if (window == target.load() && epoch == generation.load()) {
        if (count == capacity) {
            // Drop discontinuous movement rather than replaying a partial flick.
            head = count = 0;
            ring[count++] = {InputReport::focusLost, 0, 0, 0};
        }
        ring[(head + count++) % capacity] = {kind, seconds, dx, dy};
        if (kind == InputReport::destroyed) target.store(nullptr);
    }
    ReleaseSRWLockExclusive(&lock);
}

LRESULT CALLBACK onMessage(int code, WPARAM removed, LPARAM data)
{
    const auto epoch = generation.load();
    const HWND window = target.load();
    if (window && code == HC_ACTION && removed == PM_REMOVE && data) {
        const auto& msg = *reinterpret_cast<const MSG*>(data);
        if (msg.hwnd == window && msg.message == WM_INPUT) {
            RAWINPUT input{};
            UINT size = sizeof(input);
            const UINT copied = GetRawInputData(reinterpret_cast<HRAWINPUT>(msg.lParam), RID_INPUT,
                                                &input, &size, sizeof(RAWINPUTHEADER));
            if (copied != static_cast<UINT>(-1) && copied >= sizeof(RAWINPUTHEADER)) {
                if (input.header.dwType == RIM_TYPEMOUSE &&
                    copied >= sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE) &&
                    !(input.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) &&
                    (input.data.mouse.lLastX || input.data.mouse.lLastY)) {
                    publish(window, epoch, InputReport::motion,
                            input.data.mouse.lLastX, input.data.mouse.lLastY);
                } else if (input.header.dwType == RIM_TYPEKEYBOARD &&
                           copied >= sizeof(RAWINPUTHEADER) + sizeof(RAWKEYBOARD) &&
                           input.data.keyboard.VKey == VK_F8) {
                    publish(window, epoch, (input.data.keyboard.Flags & RI_KEY_BREAK)
                        ? InputReport::f8Up : InputReport::f8Down);
                }
            }
        } else if (msg.hwnd == window && msg.wParam == VK_F8 &&
                   (msg.message == WM_KEYUP || (msg.message == WM_KEYDOWN && !(msg.lParam & (1L << 30))))) {
            publish(window, epoch, msg.message == WM_KEYUP ? InputReport::f8Up : InputReport::f8Down);
        }
    }
    return CallNextHookEx(nullptr, code, removed, data);
}

LRESULT CALLBACK onLifecycle(int code, WPARAM param, LPARAM data)
{
    const auto epoch = generation.load();
    const HWND window = target.load();
    if (window && code == HC_ACTION && data) {
        const auto& msg = *reinterpret_cast<const CWPSTRUCT*>(data);
        if (msg.hwnd == window && (msg.message == WM_KILLFOCUS || msg.message == WM_NCDESTROY))
            publish(window, epoch, msg.message == WM_KILLFOCUS ? InputReport::focusLost : InputReport::destroyed);
    }
    return CallNextHookEx(nullptr, code, param, data);
}
} // namespace

void deactivateOnUnload()
{
    // Called under loader lock. Leave any residual hooks inert until the
    // next attach or thread exit. Normal swapchain teardown unhooks eagerly.
    target.store(nullptr);
    ++generation;
}

void stopObserving()
{
    deactivateOnUnload();
    if (messages) UnhookWindowsHookEx(messages);
    if (lifecycle) UnhookWindowsHookEx(lifecycle);
    messages = lifecycle = nullptr;
    if (installer) CloseHandle(installer);
    installer = nullptr;
    AcquireSRWLockExclusive(&lock);
    count = head = 0;
    ReleaseSRWLockExclusive(&lock);
}

bool observing(HWND window)
{
    return window && target.load() == window && IsWindow(window) && installer &&
           WaitForSingleObject(installer, 0) == WAIT_TIMEOUT;
}

bool observe(HWND window)
{
    stopObserving();
    if (!window || !IsWindow(window)) return false;
    DWORD pid{};
    const DWORD thread = GetWindowThreadProcessId(window, &pid);
    if (!thread || pid != GetCurrentProcessId()) return false;
    HMODULE module{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            reinterpret_cast<LPCWSTR>(&target), &module)) return false;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                         &installer, SYNCHRONIZE, FALSE, 0)) return false;
    messages = SetWindowsHookExW(WH_GETMESSAGE, onMessage, module, thread);
    if (messages) lifecycle = SetWindowsHookExW(WH_CALLWNDPROC, onLifecycle, module, thread);
    if (!messages || !lifecycle) {
        const DWORD error = GetLastError();
        stopObserving();
        SetLastError(error);
        return false;
    }
    target.store(window);
    return true;
}

unsigned drain(InputReport* reports, unsigned limit)
{
    if (!reports || limit == 0) return 0;
    AcquireSRWLockExclusive(&lock);
    unsigned n = 0;
    while (n < limit && count) {
        reports[n++] = ring[head];
        head = (head + 1) % capacity;
        --count;
    }
    ReleaseSRWLockExclusive(&lock);
    return n;
}
} // namespace framewarp
