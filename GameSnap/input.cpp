#include "pch.h"

#include <commctrl.h>
#include <shellapi.h>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")

#include "input.h"
#include "ui_bridge.h"

namespace gamesnap {
    namespace {

        constexpr wchar_t kGameInputDownloadUrl[] =
            L"https://github.com/microsoftconnect/GameInput/releases/latest/download/GameInputRedist.msi";
        constexpr int kDownloadButton = 100;

        HRESULT CALLBACK failure_prompt_callback(HWND window, UINT notification, WPARAM, LPARAM,
                                                 LONG_PTR context) noexcept {
            const auto& stop = *reinterpret_cast<std::atomic<bool> const*>(context);
            if ((notification == TDN_CREATED || notification == TDN_TIMER) &&
                stop.load(std::memory_order_acquire))
                ::SendMessageW(window, TDM_CLICK_BUTTON, IDCANCEL, 0);
            return S_OK;
        }

        void show_gameinput_failure(HRESULT error, std::atomic<bool> const& stop) {
            if (stop.load(std::memory_order_acquire))
                return;

            // Shell 扩展可能要求 STA；这里不用捕获线程的 MTA ComApartment。
            const HRESULT com_result = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            ScopeExit uninitialize([com_result] {
                if (SUCCEEDED(com_result))
                    ::CoUninitialize();
            });
            if (FAILED(com_result))
                SPDLOG_WARN("GameInput 提示线程初始化 COM 失败: {}", describe_hresult(com_result));
            const std::wstring detail =
                L"手柄 Share 键暂时不可用，键盘截图热键仍可使用。\n\n"
                L"请安装或更新微软 GameInput 运行时，然后重新启动 GameSnap。\n"
                L"点击“下载 MSI”将打开微软官方发布的 GameInputRedist.msi 下载链接。\n\n错误：" +
                utf8_to_wstring(describe_hresult(error));
            const TASKDIALOG_BUTTON buttons[] = {{kDownloadButton, L"下载 MSI"}, {IDCANCEL, L"稍后"}};
            TASKDIALOGCONFIG dialog{};
            dialog.cbSize = sizeof(dialog);
            dialog.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_CALLBACK_TIMER | TDF_SIZE_TO_CONTENT;
            dialog.pszWindowTitle = L"GameSnap — GameInput 启用失败";
            dialog.pszMainIcon = TD_WARNING_ICON;
            dialog.pszMainInstruction = L"无法启用手柄截图热键";
            dialog.pszContent = detail.c_str();
            dialog.cButtons = static_cast<UINT>(std::size(buttons));
            dialog.pButtons = buttons;
            dialog.nDefaultButton = kDownloadButton;
            dialog.pfCallback = failure_prompt_callback;
            dialog.lpCallbackData = reinterpret_cast<LONG_PTR>(&stop);

            int selected = IDCANCEL;
            const HRESULT result = ::TaskDialogIndirect(&dialog, &selected, nullptr, nullptr);
            if (FAILED(result)) {
                SPDLOG_ERROR("显示 GameInput 安装提示失败: {}；下载地址: {}",
                             describe_hresult(result), wstring_to_utf8(kGameInputDownloadUrl));
                return;
            }
            if (selected != kDownloadButton || stop.load(std::memory_order_acquire))
                return;

            // Shell 调用也放在提示线程，不能占用低层键盘钩子的消息泵。
            SHELLEXECUTEINFOW launch{};
            launch.cbSize = sizeof(launch);
            launch.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
            launch.lpVerb = L"open";
            launch.lpFile = kGameInputDownloadUrl;
            launch.nShow = SW_SHOWNORMAL;
            if (!::ShellExecuteExW(&launch))
                SPDLOG_ERROR("打开 GameInput 下载链接失败 (Win32 错误 {})；下载地址: {}",
                             ::GetLastError(), wstring_to_utf8(kGameInputDownloadUrl));
        }

        bool hotkey_modifiers_match(UINT required) {
            UINT current = 0;
            if ((::GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0)
                current |= MOD_CONTROL;
            if ((::GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0)
                current |= MOD_SHIFT;
            if ((::GetAsyncKeyState(VK_MENU) & 0x8000) != 0)
                current |= MOD_ALT;
            if ((::GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 || (::GetAsyncKeyState(VK_RWIN) & 0x8000) != 0)
                current |= MOD_WIN;
            return current == required;
        }

        // 低层钩子的回调是静态函数，通过这个指针找到当前实例。
        // 同一时刻只会有一个 InputThread（进程级单例）。
        // 用函数内静态变量而不是全局变量：便于初始化顺序，也避免 [avoid-non-const-global-variables]。
        std::atomic<InputThread*>& hook_target() {
            static std::atomic<InputThread*> target{nullptr};
            return target;
        }

    }  // namespace

    InputThread::InputThread(Config config, std::shared_ptr<CommandQueue> commands, std::shared_ptr<UiBridge> ui)
        : config_(std::move(config)), commands_(std::move(commands)), ui_(std::move(ui)) {}

    InputThread::~InputThread() {
        try {
            stop();
            join();
        } catch (...) {  // NOLINT(bugprone-empty-catch): 析构函数不能抛
        }
    }

    void InputThread::start() {
        thread_ = std::thread([this] {
            try {
                run();
            } catch (std::exception const& e) {
                SPDLOG_CRITICAL("input 线程异常退出: {}", e.what());
            } catch (...) {
                SPDLOG_CRITICAL("input 线程异常退出");
            }
        });
    }

    void InputThread::stop() {
        stop_.store(true, std::memory_order_release);
        const DWORD id = thread_id_.load(std::memory_order_acquire);
        if (id != 0 && ::PostThreadMessageW(id, WM_QUIT, 0, 0) == 0) {
            const DWORD error = ::GetLastError();
            if (error != ERROR_INVALID_THREAD_ID)
                SPDLOG_DEBUG("PostThreadMessageW(WM_QUIT) 失败: {}", error);
        }
    }

    void InputThread::join() {
        if (thread_.joinable())
            thread_.join();
        if (failure_prompt_thread_.joinable())
            failure_prompt_thread_.join();
        thread_id_.store(0, std::memory_order_release);
    }

    void InputThread::notify_gameinput_failure(HRESULT error) {
        // stop() 只写原子量，不访问这里创建的 thread 对象，避免启动/退出竞争。
        try {
            failure_prompt_thread_ = std::thread([this, error] {
                try {
                    ::SetThreadDescription(::GetCurrentThread(), L"GameSnap.GameInputPrompt");
                    show_gameinput_failure(error, stop_);
                } catch (std::exception const& e) {
                    SPDLOG_ERROR("GameInput 安装提示异常: {}", e.what());
                } catch (...) {
                    SPDLOG_ERROR("GameInput 安装提示异常");
                }
            });
        } catch (std::exception const& e) {
            SPDLOG_ERROR("无法启动 GameInput 安装提示线程: {}", e.what());
        }
    }

    void InputThread::run() {
        ComApartment apartment;
        if (!apartment.ok())
            SPDLOG_WARN("input 线程初始化 COM 失败: {}", describe_hresult(apartment.result()));

        ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        ::SetThreadDescription(::GetCurrentThread(), L"GameSnap.Input");

        thread_id_.store(::GetCurrentThreadId(), std::memory_order_release);
        // 强制创建线程消息队列；否则 stop() 在 GetMessage 之前 PostThreadMessageW 会失败。
        MSG queue_probe{};
        ::PeekMessageW(&queue_probe, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

        // 先初始化 GameInput：它偶尔会阻塞几秒（服务不可用时），
        // 放在安装键盘钩子之前，避免这几秒里全局键盘输入被卡住。
        const HRESULT gameinput_hr = gi::GameInputCreate(game_input_.put());
        if (FAILED(gameinput_hr)) {
            // E_NOINTERFACE 表示机器上的 GameInput 运行时比 SDK 头旧（缺 v4 接口）：
            // Windows 自带的运行时也可能缺少 v4 接口，需要安装新版 MSI。
            SPDLOG_WARN(
                "GameInput 初始化失败，手柄 Share 键不可用（键盘热键不受影响）: {}；"
                "请通过弹窗下载并安装 GameInputRedist.msi，然后重启 GameSnap",
                describe_hresult(gameinput_hr));
            notify_gameinput_failure(gameinput_hr);
        } else {
            // 托盘程序没有前台窗口，而 GameInput 默认只把读数派发给“当前聚焦”的进程：
            // 不开后台输入时，下面的读数回调永远不会被调用（实测手柄 Share 键完全没反应）。
            game_input_->EnableBackgroundInput(true);

            // 设备回调只用于日志：确认手柄有没有被识别、有没有 Share 键。
            const HRESULT device_hr = game_input_->RegisterDeviceCallback(
                nullptr, gi::GameInputKindGamepad, this, &InputThread::device_callback, &device_token_);
            if (FAILED(device_hr)) {
                SPDLOG_DEBUG("注册手柄设备回调失败: {}", describe_hresult(device_hr));
                device_token_ = 0;
            }

            // 手柄用 GameInput 读数回调；回调在 GameInput 的派发线程上执行，context 传 this。
            const HRESULT register_hr = game_input_->RegisterReadingCallback(
                nullptr, gi::GameInputKindSystemButton, this, &InputThread::reading_callback, &reading_token_);
            if (FAILED(register_hr)) {
                SPDLOG_WARN("注册手柄读数回调失败: {}", describe_hresult(register_hr));
                reading_token_ = 0;
                notify_gameinput_failure(register_hr);
            } else {
                SPDLOG_INFO("手柄 Share 键已启用（GameInput，后台输入已打开）");
            }
        }

        // 低层键盘钩子：可以拿到全屏游戏（包括独占全屏）的按键。
        hook_target().store(this, std::memory_order_release);
        hook_ = ::SetWindowsHookExW(
            WH_KEYBOARD_LL, &InputThread::keyboard_proc, ::GetModuleHandleW(nullptr), 0);
        if (hook_ == nullptr) {
            const DWORD error = ::GetLastError();
            if (error == ERROR_ACCESS_DENIED) {
                SPDLOG_ERROR("安装键盘钩子被拒绝（Win32 错误 {}），键盘热键不可用；"
                             "请以管理员身份重新启动 GameSnap，或检查目标程序的完整性级别",
                             error);
            } else {
                SPDLOG_ERROR("安装键盘钩子失败 (Win32 错误 {})，键盘热键不可用", error);
            }
        }

        // stop() 可能在消息队列就绪之前就被调用，这里补一次唤醒。
        if (stop_.load(std::memory_order_acquire))
            if (::PostThreadMessageW(thread_id_.load(std::memory_order_acquire), WM_QUIT, 0, 0) == 0)
                SPDLOG_DEBUG("PostThreadMessageW(WM_QUIT) 失败: {}", ::GetLastError());

        MSG message;
        while (::GetMessageW(&message, nullptr, 0, 0) > 0) {
            ::TranslateMessage(&message);
            ::DispatchMessageW(&message);
        }

        hook_target().store(nullptr, std::memory_order_release);
        if (hook_ != nullptr) {
            ::UnhookWindowsHookEx(hook_);
            hook_ = nullptr;
        }
        if (game_input_ && reading_token_ != 0) {
            // 微软文档语义：UnregisterCallback 返回后不会再派发新回调；
            // 因此在 run() 退出前反注册，reading_callback 里的裸 this 是安全的。
            game_input_->UnregisterCallback(reading_token_);
            reading_token_ = 0;
        }
        if (game_input_ && device_token_ != 0) {
            game_input_->UnregisterCallback(device_token_);
            device_token_ = 0;
        }
        game_input_ = nullptr;

        SPDLOG_INFO("input 线程退出");
    }

    LRESULT CALLBACK InputThread::keyboard_proc(int code, WPARAM wparam, LPARAM lparam) {
        if (code == HC_ACTION) {
            auto* self = hook_target().load(std::memory_order_acquire);
            if (self != nullptr) {
                const bool down = wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN;
                const bool up = wparam == WM_KEYUP || wparam == WM_SYSKEYUP;
                if (down || up) {
                    const auto* info = reinterpret_cast<KBDLLHOOKSTRUCT const*>(lparam);  // NOLINT(performance-no-int-to-ptr): Win32 的 LPARAM 约定
                    if (info != nullptr && info->vkCode == self->config_.hotkey_vk) {
                        bool handled = false;
                        // 钩子回调里绝不能抛异常：抛出去会直接终止进程，
                        // 而且会卡住整台机器的键盘输入。
                        try {
                            if (up) {
                                const bool was_down = self->key_down_;
                                self->on_hotkey(false);
                                handled = self->config_.hotkey_swallow && was_down;
                            } else if (down && hotkey_modifiers_match(self->config_.hotkey_modifiers)) {
                                self->on_hotkey(true);
                                handled = self->config_.hotkey_swallow;
                            }
                        } catch (std::exception const& e) {
                            SPDLOG_ERROR("处理热键时异常: {}", e.what());
                        } catch (...) {
                            SPDLOG_ERROR("处理热键时异常");
                        }
                        if (handled)
                            return 1;
                    }
                }
            }
        }
        return ::CallNextHookEx(nullptr, code, wparam, lparam);
    }

    void InputThread::on_hotkey(bool down) {
        if (down) {
            // 按住不放会产生连续的 WM_KEYDOWN，只在第一次按下时触发。
            // 只会在本线程的钩子回调里访问，不需要原子量。
            if (key_down_)
                return;
            key_down_ = true;
            trigger(SteadyClock::now());
        } else {
            key_down_ = false;
        }
    }

    void InputThread::trigger(SteadyClock::time_point when) {
        Command command;
        command.kind = CommandKind::Trigger;
        command.enqueued = when;
        if (ui_)
            command.sequence = ui_->on_trigger();
        // 键盘钩子线程和 GameInput 回调线程都会调用；一次按键只入队一次，
        // 用不带 token 的 enqueue，避免两个线程共享同一个 ProducerToken。
        commands_->enqueue(command);
    }

    void CALLBACK InputThread::device_callback([[maybe_unused]] gi::GameInputCallbackToken callback_token,
                                               void* context, gi::GameInputDeviceEvent device_event,
                                               gi::IGameInputDevice* device) {
        if (device == nullptr)
            return;
        const bool connected = device_event == gi::GameInputDeviceEventConnected;
        if (!connected)
            return;

        // 只打日志，方便排查“手柄没反应”：能看出手柄识别到没有、有没有 Share 键。
        const gi::GameInputSystemButtons system_buttons = device->GetSupportedSystemButtons();
        const bool has_share = (system_buttons & gi::GameInputSystemButtonShare) != 0;
        (void)context;
        if (has_share)
            SPDLOG_INFO("检测到手柄，支持 Share 键（0x{:X}）", static_cast<unsigned>(system_buttons));
        else
            SPDLOG_INFO("检测到手柄，但该手柄没有 Share 键（支持的系统键 0x{:X}）；手柄热键需要 Xbox 系列手柄",
                        static_cast<unsigned>(system_buttons));
    }

    void InputThread::on_reading(gi::IGameInputReading& reading) {
        gi::GameInputSystemButtons buttons{};
        if (!reading.GetSystemButtonState(&buttons))
            return;

        const bool share = (buttons & gi::GameInputSystemButtonShare) != 0;
        if (share && !share_latched_.exchange(true, std::memory_order_acq_rel)) {
            SPDLOG_INFO("手柄 Share 键触发截图");
            trigger(SteadyClock::now());
        } else if (!share) {
            share_latched_.store(false, std::memory_order_release);
        }
    }

    void CALLBACK InputThread::reading_callback([[maybe_unused]] gi::GameInputCallbackToken callback_token,
                                                void* context, gi::IGameInputReading* reading) {
        auto* self = static_cast<InputThread*>(context);
        if (self == nullptr || reading == nullptr)
            return;
        try {
            self->on_reading(*reading);
        } catch (...) {  // NOLINT(bugprone-empty-catch): GameInput 回调里不能抛异常
        }
    }

}  // namespace gamesnap
