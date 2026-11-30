// LocalPortBridge: Win32 window hosting a WebView2 panel (ui/index.html).
// The page talks to the program through WebView2 messages only; no local web server is opened.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <objbase.h>
#include <WebView2.h>

#include "controller.h"
#include "resource.h"
#include "text_utils.h"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace {

namespace fs = std::filesystem;

constexpr wchar_t kAppName[] = L"LocalPortBridge";
constexpr wchar_t kWindowClass[] = L"LocalPortBridgeWindow";

constexpr IID kEnvironmentHandlerId =
    {0x4e8a3389, 0xc9d8, 0x4bd2, {0xb6, 0xb5, 0x12, 0x4f, 0xee, 0x6c, 0xc1, 0x4d}};
constexpr IID kControllerHandlerId =
    {0x6c4819f3, 0xc9b7, 0x4260, {0x81, 0x27, 0xc9, 0xf5, 0xbd, 0xe7, 0xf6, 0x8c}};
constexpr IID kMessageHandlerId =
    {0x57213f19, 0x00e6, 0x49fa, {0x8e, 0x07, 0x89, 0x8e, 0xa0, 0x1e, 0xcb, 0xd2}};

// Minimal COM object around a lambda, so the code does not depend on WRL.
template <class Interface, class First, class Second>
class Handler final : public Interface {
public:
    using Function = std::function<HRESULT(First, Second)>;
    static Handler* create(const IID& id, Function function) { return new Handler(id, std::move(function)); }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** object) override {
        if (!object) return E_POINTER;
        if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, id_)) {
            *object = static_cast<Interface*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --references_;
        if (left == 0) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE Invoke(First first, Second second) override { return function_(first, second); }

private:
    Handler(const IID& id, Function function) : id_(id), function_(std::move(function)) {}
    const IID id_;
    Function function_;
    std::atomic<ULONG> references_{1};
};

using EnvironmentHandler =
    Handler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler, HRESULT, ICoreWebView2Environment*>;
using ControllerHandler =
    Handler<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler, HRESULT, ICoreWebView2Controller*>;
using MessageHandler =
    Handler<ICoreWebView2WebMessageReceivedEventHandler, ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs*>;

HWND g_window = nullptr;
ICoreWebView2Controller* g_webController = nullptr;
ICoreWebView2* g_webView = nullptr;
std::unique_ptr<lpb::Controller> g_controller;

fs::path executableDir() {
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, &buffer[0], static_cast<DWORD>(buffer.size()));
    buffer.resize(length);
    return fs::path(buffer).parent_path();
}

std::wstring loadPage() {
    HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_UI_PAGE), MAKEINTRESOURCEW(10) /* RT_RCDATA */);
    if (!resource) return L"";
    HGLOBAL data = LoadResource(nullptr, resource);
    if (!data) return L"";
    const char* bytes = static_cast<const char*>(LockResource(data));
    return lpb::widen(std::string(bytes, SizeofResource(nullptr, resource)));
}

void reportWebViewError(HRESULT result) {
    wchar_t text[512];
    swprintf(text, 512,
        L"Не вдалося запустити інтерфейс (WebView2), код 0x%08lX.\n"
        L"Встановіть Microsoft Edge WebView2 Runtime і покладіть програму в папку з правом запису.\n\n"
        L"Could not start the WebView2 interface. Install the WebView2 Runtime and run the program "
        L"from a writable folder.",
        static_cast<unsigned long>(result));
    MessageBoxW(g_window, text, kAppName, MB_ICONERROR);
    DestroyWindow(g_window);
}

void resizeWebView() {
    if (!g_webController) return;
    RECT bounds{};
    GetClientRect(g_window, &bounds);
    g_webController->put_Bounds(bounds);
}

HRESULT onMessage(ICoreWebView2* sender, ICoreWebView2WebMessageReceivedEventArgs* args) {
    LPWSTR raw = nullptr;
    if (!g_controller || FAILED(args->TryGetWebMessageAsString(&raw)) || !raw) return S_OK;
    const std::string message = lpb::narrow(raw);
    CoTaskMemFree(raw);
    const std::wstring reply = lpb::widen(g_controller->handle(message));
    return sender->PostWebMessageAsString(reply.c_str());
}

HRESULT onControllerCreated(HRESULT result, ICoreWebView2Controller* controller) {
    if (FAILED(result) || !controller) {
        reportWebViewError(result);
        return result;
    }
    g_webController = controller;
    g_webController->AddRef();
    g_webController->get_CoreWebView2(&g_webView);
    resizeWebView();

    auto* handler = MessageHandler::create(kMessageHandlerId, onMessage);
    EventRegistrationToken token{};
    g_webView->add_WebMessageReceived(handler, &token);
    handler->Release();

    g_webView->NavigateToString(loadPage().c_str());
    return S_OK;
}

void initWebView() {
    const std::wstring userData = (executableDir() / "WebView2UserData").wstring();
    auto* handler = EnvironmentHandler::create(kEnvironmentHandlerId,
        [](HRESULT result, ICoreWebView2Environment* environment) -> HRESULT {
            if (FAILED(result) || !environment) {
                reportWebViewError(result);
                return result;
            }
            auto* next = ControllerHandler::create(kControllerHandlerId, onControllerCreated);
            const HRESULT created = environment->CreateCoreWebView2Controller(g_window, next);
            next->Release();
            if (FAILED(created)) reportWebViewError(created);
            return created;
        });
    const HRESULT started = CreateCoreWebView2EnvironmentWithOptions(nullptr, userData.c_str(), nullptr, handler);
    handler->Release();
    if (FAILED(started)) reportWebViewError(started);
}

void closeWebView() {
    if (g_webView) {
        g_webView->Release();
        g_webView = nullptr;
    }
    if (g_webController) {
        g_webController->Close();
        g_webController->Release();
        g_webController = nullptr;
    }
}

LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_SIZE:
        resizeWebView();
        return 0;
    case 0x02E0: {  // WM_DPICHANGED
        const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(window, nullptr, suggested->left, suggested->top, suggested->right - suggested->left,
                     suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_DESTROY:
        closeWebView();
        if (g_controller) g_controller->stopAll();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

// Renders the window sharply on scaled displays; returns the scale factor in percent.
int enableDpiAwareness() {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    using SetContext = BOOL(WINAPI*)(HANDLE);
    using GetDpi = UINT(WINAPI*)();
    auto setContext = reinterpret_cast<SetContext>(
        reinterpret_cast<void*>(GetProcAddress(user32, "SetProcessDpiAwarenessContext")));
    auto getDpi = reinterpret_cast<GetDpi>(reinterpret_cast<void*>(GetProcAddress(user32, "GetDpiForSystem")));
    if (setContext) setContext(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4)));  // per-monitor aware v2
    return getDpi ? static_cast<int>(getDpi()) * 100 / 96 : 100;
}

// Two copies from one folder would fight for the same ports and overwrite each other's rules.
bool activateRunningInstance() {
    const std::wstring mutexName =
        L"Local\\LocalPortBridge-" + std::to_wstring(std::hash<std::wstring>{}(executableDir().wstring()));
    CreateMutexW(nullptr, FALSE, mutexName.c_str());  // released by Windows when the process exits
    if (GetLastError() != ERROR_ALREADY_EXISTS) return false;
    if (HWND other = FindWindowW(kWindowClass, nullptr)) {
        ShowWindow(other, SW_RESTORE);
        SetForegroundWindow(other);
    }
    return true;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int showCommand) {
    if (activateRunningInstance()) return 0;
    const int scale = enableDpiAwareness();

    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    g_controller = std::make_unique<lpb::Controller>(executableDir());
    g_controller->start();

    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = windowProc;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = kWindowClass;
    windowClass.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));  // IDC_ARROW
    windowClass.hbrBackground = CreateSolidBrush(RGB(15, 20, 26));
    windowClass.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_APP_ICON));
    windowClass.hIconSm = static_cast<HICON>(LoadImageW(instance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
        GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    RegisterClassExW(&windowClass);

    g_window = CreateWindowExW(0, kWindowClass, kAppName, WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
        1180 * scale / 100, 780 * scale / 100, nullptr, nullptr, instance, nullptr);
    ShowWindow(g_window, showCommand);
    initWebView();

    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }

    g_controller.reset();
    CoUninitialize();
    WSACleanup();
    return 0;
}
