#include "common/hook_protocol.h"
#include "hook/native_input.h"
#include "explorer/native_tab_guard.h"
#include "explorer/folder_location.h"
#include "explorer/native_frame.h"
#include "chrome/tab_strip.h"

#include <commctrl.h>
#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

namespace {

constexpr UINT_PTR kSubclass = 0x514b4750;
constexpr GUID kEmptyNonce{};
constexpr wchar_t kBindingProperty[] = L"QTabs.Attachment";
using ProcessHandle = std::unique_ptr<void, decltype(&CloseHandle)>;

// One attachment per Explorer UI thread. The window property binds its HWND
// lifetime; never restore a reused handle. Commit defers teardown while creating
// chrome; root/child callback keepalives protect every later reentrant operation.
struct Attachment {
    ~Attachment()
    {
        if (exchange) UnmapViewOfFile(exchange);
        if (target && GetPropW(target, kBindingProperty) == this) RemovePropW(target, kBindingProperty);
    }
    HWND target = nullptr;
    HWND sender = nullptr;
    GUID nonce{};
    ProcessHandle controller{nullptr, CloseHandle};
    ProcessHandle lease{nullptr, CloseHandle};
    ProcessHandle input_changed{nullptr, CloseHandle};
    quickky::GuardRequest identity;
    WINDOWPLACEMENT original{sizeof(WINDOWPLACEMENT)};
    bool original_visible = true;
    bool changed = false;
    bool committed = false;
    bool layout_pending = false;
    bool initializing = false;
    bool stop_requested = false;
    bool restore_allowed = true;
    HHOOK keyboard = nullptr;
    quickky::TabStrip strip;
    UINT_PTR timer = 0;
    quickky::NativeTabGuard guard;
    std::shared_ptr<quickky::NativeFrame> native;
    ProcessHandle mapping{nullptr, CloseHandle};
    ProcessHandle completed{nullptr, CloseHandle};
    quickky::NativeExchange* exchange = nullptr;
    std::unique_ptr<quickky::NativeExchange> pending;
    quickky::GuardCommand pending_command = quickky::GuardCommand::NativeSnapshot;
    std::uint64_t sequence = 0;
    UINT_PTR native_timer = 0;
    ULONGLONG native_started = 0;
    bool native_executing = false;
    bool selection_applied = false;
    bool selection_folder_ready = false;
    std::uint64_t input_epoch = 0;
    quickky::SelectionStability selection_stability;
    std::optional<quickky::FolderSelection> selection_sample;
    quickky::OwnedPidl sample_folder;
    GUID sample_tab{};
};

thread_local std::shared_ptr<Attachment> attachment;
thread_local UINT native_message = 0;
thread_local UINT layout_message = 0;
LRESULT CALLBACK RootProcedure(HWND, UINT, WPARAM, LPARAM, UINT_PTR, DWORD_PTR);
LRESULT CALLBACK Keyboard(int, WPARAM, LPARAM);

bool Decode(LPARAM parameter, quickky::GuardRequest& request)
{
    const auto data = reinterpret_cast<const COPYDATASTRUCT*>(parameter);
    if (!data || data->dwData != quickky::kGuardProtocol ||
        data->cbData != sizeof(request) || !data->lpData) return false;
    std::memcpy(&request, data->lpData, sizeof(request));
    return request.size == sizeof(request) && request.version == quickky::kGuardVersion &&
        request.count <= quickky::kMaxWorkspaceTabs;
}

void Detach(bool restore = true)
{
    if (attachment && attachment->input_changed) SetEvent(attachment->input_changed.get());
    if (attachment && attachment->initializing) {
        attachment->stop_requested = true;
        attachment->restore_allowed = attachment->restore_allowed && restore;
        attachment->guard.Stop();
        attachment->strip.Hide();
        if (attachment->native) attachment->native->StopPlus();
        return;
    }
    auto old = std::move(attachment);
    if (!old) return;
    // Clear thread ownership before Win32 teardown can reenter our callbacks.
    if (old->timer) KillTimer(nullptr, old->timer);
    if (old->native_timer) KillTimer(nullptr, old->native_timer);
    if (old->keyboard) UnhookWindowsHookEx(old->keyboard);
    old->guard.Stop();
    old->strip.Hide();
    if (old->native) old->native->StopPlus();
    if (GetPropW(old->target, kBindingProperty) == old.get()) {
        RemoveWindowSubclass(old->target, RootProcedure, kSubclass);
    }
    if (restore && old->changed && GetPropW(old->target, kBindingProperty) == old.get()) {
        auto placement = old->original;
        if (!old->original_visible) placement.showCmd = SW_HIDE;
        SetWindowPlacement(old->target, &placement);
    }
}

bool ControllerAvailable()
{
    return attachment && !attachment->stop_requested &&
        WaitForSingleObject(attachment->controller.get(), 0) == WAIT_TIMEOUT &&
        (!attachment->lease || WaitForSingleObject(attachment->lease.get(), 0) == WAIT_TIMEOUT);
}

void CALLBACK CheckController(HWND, UINT, UINT_PTR timer, DWORD)
{
    if (attachment && attachment->timer == timer &&
        (!ControllerAvailable() ||
         (attachment->identity.workspace != 2 &&
          (quickky::NativeTabGuard::CountTabs(attachment->target) != 1 ||
           (attachment->identity.workspace != 0 && attachment->committed && !attachment->strip.alive()))))) Detach();
}

bool SendInput(quickky::TabInput action, std::uint64_t tab)
{
    try {
        if (!attachment || !attachment->lease || !attachment->committed || !ControllerAvailable()) return false;
        const auto lifetime = attachment;
        auto request = lifetime->identity;
        request.command = quickky::GuardCommand::Input;
        request.input = action;
        request.input_tab = tab;
        COPYDATASTRUCT data{quickky::kGuardProtocol, sizeof(request), &request};
        std::vector<unsigned char> snapshot;
        if (action == quickky::TabInput::New) {
            const auto folder = quickky::ResolveFolder(lifetime->target);
            if (!folder || attachment != lifetime || !ControllerAvailable()) return false;
            const auto bytes = ILGetSize(folder->pidl.get());
            if (!bytes || bytes > quickky::kMaxFolderSnapshotBytes) return false;
            snapshot.resize(sizeof(request) + bytes);
            request.size = static_cast<std::uint32_t>(snapshot.size());
            std::memcpy(snapshot.data(), &request, sizeof(request));
            std::memcpy(snapshot.data() + sizeof(request), folder->pidl.get(), bytes);
            data.cbData = request.size;
            data.lpData = snapshot.data();
        }
        DWORD_PTR result = 0;
        return SendMessageTimeoutW(attachment->sender, WM_COPYDATA,
            reinterpret_cast<WPARAM>(attachment->target), reinterpret_cast<LPARAM>(&data),
            SMTO_ABORTIFHUNG | SMTO_BLOCK, 500, &result) != 0 && result == 1;
    } catch (...) { return false; } // No C++ exception may cross a Win32 hook callback.
}

LRESULT CALLBACK Keyboard(int code, WPARAM wparam, LPARAM lparam)
{
    try {
    if (code >= 0 && wparam == PM_REMOVE && attachment && attachment->lease &&
        attachment->committed) {
        auto message = reinterpret_cast<MSG*>(lparam);
        if (message && GetAncestor(message->hwnd, GA_ROOT) == attachment->target &&
            quickky::IsNativeTransferInput(message->message, message->wParam)) {
            ++attachment->input_epoch;
            if (attachment->input_changed) SetEvent(attachment->input_changed.get());
        }
        if (message && message->message == WM_KEYDOWN &&
            (message->wParam == 'T' || (attachment->identity.workspace != 2 &&
             (message->wParam == 'W' || message->wParam == VK_TAB))) &&
            GetAncestor(message->hwnd, GA_ROOT) == attachment->target &&
            (GetKeyState(VK_CONTROL) & 0x8000) &&
            !(message->wParam == 'T' && (GetKeyState(VK_SHIFT) & 0x8000)) &&
            ControllerAvailable()) {
            bool handled = true;
            if (attachment->identity.workspace == 2) {
                handled = false;
                if (message->wParam == 'T' && !(GetKeyState(VK_SHIFT) & 0x8000)) {
                    const auto lifetime = attachment;
                    quickky::FolderLocation folder;
                    std::vector<GUID> tabs;
                    GUID active{};
                    GUID created{};
                    handled = lifetime->native && lifetime->native->Snapshot(tabs, active, folder) &&
                        attachment == lifetime && ControllerAvailable() &&
                        SUCCEEDED(lifetime->native->Add(folder.pidl.get(), created));
                    // A failed selection can still leave one created tab. Never
                    // let Explorer repeat Ctrl+T after that partial native add.
                    handled = handled || !InlineIsEqualGUID(created, GUID{});
                }
                if (handled) message->message = WM_NULL;
                return CallNextHookEx(nullptr, code, wparam, lparam);
            }
            if (message->wParam == 'T' && !(GetKeyState(VK_SHIFT) & 0x8000)) {
                handled = SendInput(quickky::TabInput::New, 0);
            } else if (message->wParam == 'W') {
                handled = SendInput(quickky::TabInput::Close, 0);
            } else if (message->wParam == VK_TAB) {
                handled = SendInput((GetKeyState(VK_SHIFT) & 0x8000) ? quickky::TabInput::Previous :
                    quickky::TabInput::Next, 0);
            } else handled = false;
            if (handled) message->message = WM_NULL;
        }
    }
    } catch (...) { /* Leave unhandled input to Explorer; never unwind a hook. */ }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}

bool Commit()
{
    if (!attachment || !attachment->lease) return false;
    if (attachment->committed) return true;
    auto* current = attachment.get();
    if (current->initializing) return false;
    current->initializing = true;
    bool initialized = false;
    try {
        if (current->identity.workspace == 2) {
            current->native = quickky::NativeFrame::Bind(current->target);
            initialized = current->native && current->native->InstallPlus(attachment, [current] {
                return attachment.get() == current && current->committed && ControllerAvailable();
            });
        } else {
            initialized = GetWindowPlacement(current->target, &current->original) &&
                current->guard.Start(current->target);
            current->original_visible = IsWindowVisible(current->target) != FALSE;
            if (initialized && current->identity.workspace == 3) {
                initialized = current->guard.SuppressBar(attachment, [current] {
                    if (attachment.get() == current) Detach();
                });
            }
            if (initialized) initialized = current->strip.Create(current->target, SendInput, attachment,
                current->identity.workspace == 1);
        }
        if (initialized && !current->stop_requested) {
            current->keyboard = SetWindowsHookExW(WH_GETMESSAGE, Keyboard, nullptr, GetCurrentThreadId());
            initialized = current->keyboard != nullptr;
        }
    } catch (...) {
        current->initializing = false;
        Detach(current->restore_allowed);
        return false;
    }
    current->initializing = false;
    if (!initialized || !ControllerAvailable() ||
        GetPropW(current->target, kBindingProperty) != current) {
        Detach(current->restore_allowed);
        return false;
    }
    current->committed = true;
    return true;
}

bool Matches(HWND target, WPARAM sender, const quickky::GuardRequest& request)
{
    return attachment && attachment->target == target &&
        GetPropW(target, kBindingProperty) == attachment.get() &&
        attachment->sender == reinterpret_cast<HWND>(sender) &&
        request.target == reinterpret_cast<std::uint64_t>(target) &&
        InlineIsEqualGUID(request.nonce, attachment->nonce);
}

LRESULT QueueNativeCommand(const quickky::GuardRequest& request)
{
    const auto lifetime = attachment;
    if (!lifetime || !lifetime->committed || !lifetime->native || !lifetime->exchange || lifetime->pending ||
        (request.command != quickky::GuardCommand::NativeSnapshot &&
         request.command != quickky::GuardCommand::NativeAdd && request.command != quickky::GuardCommand::NativeRemove &&
         request.command != quickky::GuardCommand::NativeReveal &&
         request.command != quickky::GuardCommand::NativeCapture &&
         request.command != quickky::GuardCommand::NativeRestore)) return 0;
    auto shared = lifetime->exchange;
    if (shared->version != quickky::kGuardVersion || shared->request != request.input_tab ||
        shared->request <= lifetime->sequence || InterlockedCompareExchange(&shared->state, 1, 0) != 0) return 0;
    lifetime->pending = std::make_unique<quickky::NativeExchange>();
    std::memcpy(lifetime->pending.get(), shared, sizeof(quickky::NativeExchange));
    lifetime->sequence = lifetime->pending->request;
    lifetime->pending_command = request.command;
    lifetime->native_started = GetTickCount64();
    lifetime->selection_applied = false;
    lifetime->selection_folder_ready = false;
    lifetime->selection_stability = {};
    lifetime->selection_sample.reset();
    lifetime->sample_folder.reset();
    // Native navigation may call COM. Execute from a posted UI message rather
    // than an input-synchronous WM_COPYDATA stack, where such callouts can fail.
    return PostMessageW(lifetime->target, native_message, 0, 0) ? 1 : 0;
}

void ExecuteNativeCommand();

void CALLBACK RetryNativeCommand(HWND, UINT, UINT_PTR timer, DWORD)
{
    // TIMERPROC must not let an allocation/COM exception escape the UI pump.
    try {
        if (attachment && attachment->native_timer == timer) ExecuteNativeCommand();
    } catch (...) { Detach(); }
}

HRESULT CaptureNativeSelection(const std::shared_ptr<Attachment>& lifetime)
{
    std::vector<GUID> tabs;
    GUID active{};
    quickky::FolderLocation folder;
    quickky::FolderSelection selection;
    const auto input_epoch = lifetime->input_epoch;
    const auto result = lifetime->native->CaptureSelection(tabs, active, folder, selection);
    if (result != S_OK) { lifetime->selection_stability = {}; return result; }
    if (attachment != lifetime || !ControllerAvailable()) return E_ABORT;
    if (input_epoch != lifetime->input_epoch) { lifetime->selection_stability = {}; return E_PENDING; }
    if (lifetime->selection_sample && (!InlineIsEqualGUID(lifetime->sample_tab, active) ||
        !ILIsEqual(lifetime->sample_folder.get(), folder.pidl.get()))) return E_ABORT;
    const bool same = lifetime->selection_sample && quickky::SameSelection(*lifetime->selection_sample, selection);
    const bool settled = lifetime->selection_stability.Observe(GetTickCount64(), same, selection.selected.empty());
    auto& packet = *lifetime->pending;
    if (!settled) {
        lifetime->sample_tab = active;
        lifetime->sample_folder = std::move(folder.pidl);
        lifetime->selection_sample = std::move(selection);
        return E_PENDING;
    }
    const auto bytes = ILGetSize(folder.pidl.get());
    if (!bytes || bytes > sizeof(packet.folder) || tabs.size() > quickky::kMaxNativeTabs ||
        !quickky::EncodeSelection(selection, packet.selection, sizeof(packet.selection), packet.selection_bytes)) return E_FAIL;
    packet.count = static_cast<std::uint32_t>(tabs.size());
    std::copy(tabs.begin(), tabs.end(), packet.tabs);
    packet.active = active;
    packet.folder_bytes = bytes;
    std::memcpy(packet.folder, folder.pidl.get(), bytes);
    return S_OK;
}

void ExecuteNativeCommand()
{
    const auto lifetime = attachment;
    if (!lifetime || !lifetime->pending || !lifetime->native || !ControllerAvailable() || lifetime->native_executing) return;
    // Keep pending occupied while COM pumps messages: neither a duplicate post
    // nor a reentrant request may execute the same native mutation twice.
    lifetime->native_executing = true;
    struct Executing { bool& flag; ~Executing() { flag = false; } } executing{lifetime->native_executing};
    auto& packet = *lifetime->pending;
    const auto command = lifetime->pending_command;
    auto shared = lifetime->exchange;
    packet.result = E_ABORT;
    auto folder = quickky::CloneFolderSnapshot(packet.folder, packet.folder_bytes);
    if (command == quickky::GuardCommand::NativeCapture &&
        GetTickCount64() - lifetime->native_started >= 800) {
        packet.result = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    } else if (command == quickky::GuardCommand::NativeCapture) {
        packet.result = CaptureNativeSelection(lifetime);
    } else if (command == quickky::GuardCommand::NativeSnapshot) {
        const auto fence = [&] {
            if (attachment != lifetime || !ControllerAvailable()) return E_ABORT;
            return quickky::NativeInputFenceStatus(lifetime->input_changed.get());
        };
        std::vector<GUID> tabs;
        GUID active{};
        quickky::FolderLocation location;
        packet.result = fence();
        if (packet.result == S_OK) {
            const bool sampled = lifetime->native->Snapshot(tabs, active, location);
            packet.result = fence();
            if (packet.result == S_OK) {
                const auto size = sampled ? ILGetSize(location.pidl.get()) : 0;
                if (size && size <= sizeof(packet.folder) && tabs.size() <= quickky::kMaxNativeTabs) {
                    packet.count = static_cast<std::uint32_t>(tabs.size());
                    std::copy(tabs.begin(), tabs.end(), packet.tabs);
                    packet.active = active;
                    packet.folder_bytes = size;
                    std::memcpy(packet.folder, location.pidl.get(), size);
                } else packet.result = E_ABORT;
            }
        }
    } else if (command == quickky::GuardCommand::NativeReveal && attachment == lifetime && ControllerAvailable()) {
        packet.result = lifetime->native->Reveal(packet.active, [&] {
            return attachment == lifetime && ControllerAvailable() && lifetime->input_changed &&
                WaitForSingleObject(lifetime->input_changed.get(), 0) == WAIT_TIMEOUT;
        });
    } else if (folder && attachment == lifetime && ControllerAvailable()) {
        if (command == quickky::GuardCommand::NativeAdd) {
            // Only successful restore validation may grant a removal fence.
            if (lifetime->input_changed && SetEvent(lifetime->input_changed.get())) {
                packet.input_epoch = lifetime->input_epoch;
                packet.result = lifetime->native->Add(folder.get(), packet.created);
            }
        } else if (command == quickky::GuardCommand::NativeRemove) {
            quickky::FolderSelection selection;
            ProcessHandle peer_input(OpenEventW(SYNCHRONIZE, FALSE,
                quickky::NativeInputEventName(packet.destination_nonce).c_str()), CloseHandle);
            ProcessHandle peer_lease(OpenEventW(SYNCHRONIZE, FALSE,
                quickky::LeaseEventName(packet.destination_nonce).c_str()), CloseHandle);
            ProcessHandle peer_process(packet.destination_pid ? OpenProcess(
                PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, packet.destination_pid) : nullptr, CloseHandle);
            FILETIME created{}, exited{}, kernel{}, user{};
            const bool peer_matches = peer_process && packet.destination_started_at &&
                GetProcessTimes(peer_process.get(), &created, &exited, &kernel, &user) &&
                ((static_cast<std::uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime) ==
                    packet.destination_started_at;
            if (peer_matches && peer_input && peer_lease &&
                quickky::DecodeSelection(packet.selection, packet.selection_bytes, selection)) {
                const auto input_epoch = lifetime->input_epoch;
                packet.result = lifetime->native->Remove(packet.active, folder.get(), selection,
                    [&] {
                        if (attachment != lifetime || !ControllerAvailable() ||
                            WaitForSingleObject(peer_process.get(), 0) != WAIT_TIMEOUT ||
                            WaitForSingleObject(peer_lease.get(), 0) != WAIT_TIMEOUT) return E_ABORT;
                        const auto peer = quickky::NativeInputFenceStatus(peer_input.get());
                        if (peer != S_OK) return peer;
                        return lifetime->input_epoch == input_epoch ? S_OK : E_PENDING;
                }, [pid = packet.destination_pid] {
                    // Grant from the source process at the final non-pumping
                    // boundary: closing its last window can return activation
                    // to the launching browser before destination reveal runs.
                    if (!AllowSetForegroundWindow(pid))
                        OutputDebugStringA("QTabs: source foreground permission delegation denied\n");
                });
            }
        } else if (command == quickky::GuardCommand::NativeRestore) {
            quickky::FolderSelection selection;
            if (lifetime->input_changed && quickky::IsNativeRestoreProgress(packet.count) &&
                SetEvent(lifetime->input_changed.get()) &&
                quickky::DecodeSelection(packet.selection, packet.selection_bytes, selection)) {
                lifetime->selection_folder_ready = (packet.count & quickky::kNativeRestoreFolderReady) != 0;
                lifetime->selection_applied = (packet.count & quickky::kNativeRestoreWriteConsumed) != 0;
                bool confirmed = (packet.count & quickky::kNativeRestoreConfirmed) != 0;
                const auto input_epoch = lifetime->input_epoch;
                const auto mode = confirmed ? quickky::SelectionRestoreMode::VerifyConfirmed :
                    input_epoch != packet.input_epoch ? quickky::SelectionRestoreMode::PreserveExisting :
                    quickky::SelectionRestoreMode::Apply;
                packet.result = lifetime->native->RestoreSelection(packet.active, folder.get(), selection,
                    lifetime->selection_applied, lifetime->selection_folder_ready, [&] {
                        return attachment == lifetime && ControllerAvailable() &&
                            lifetime->input_epoch == input_epoch;
                    }, mode);
                if (attachment != lifetime || !ControllerAvailable()) packet.result = E_ABORT;
                else if (lifetime->input_epoch != input_epoch &&
                    (packet.result == S_OK || packet.result == E_ABORT)) packet.result = E_PENDING;
                else if (packet.result == S_OK) {
                    // Later polls can verify successful compensation, never
                    // rewrite it. Arm the fence only with a current validation.
                    lifetime->selection_applied = true;
                    if (!ResetEvent(lifetime->input_changed.get()) || !ControllerAvailable()) packet.result = E_ABORT;
                    else confirmed = true;
                }
                packet.count = (lifetime->selection_folder_ready ? quickky::kNativeRestoreFolderReady : 0) |
                    (lifetime->selection_applied ? quickky::kNativeRestoreWriteConsumed : 0) |
                    (confirmed ? quickky::kNativeRestoreConfirmed : 0);
            }
        }
    }
    if (packet.result == E_PENDING &&
        command == quickky::GuardCommand::NativeCapture &&
        attachment == lifetime && ControllerAvailable()) {
        if (!lifetime->native_timer)
            lifetime->native_timer = SetTimer(nullptr, 0, 25, RetryNativeCommand);
        if (lifetime->native_timer) return;
        packet.result = E_FAIL;
    }
    if (lifetime->native_timer) { KillTimer(nullptr, lifetime->native_timer); lifetime->native_timer = 0; }
    // Removing the last source tab can destroy its root and detach reentrantly.
    // The local keepalive owns this mapping until the acknowledgment is complete.
    packet.state = 1;
    std::memcpy(shared, &packet, sizeof(packet));
    InterlockedExchange(&shared->state, 2);
    SetEvent(lifetime->completed.get());
    lifetime->pending.reset();
    lifetime->selection_sample.reset();
    lifetime->sample_folder.reset();
}

LRESULT HandleRootMessage(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    if (native_message && message == native_message) { ExecuteNativeCommand(); return 0; }
    if (layout_message && message == layout_message) {
        const auto current = attachment;
        if (current && current->target == window && current->identity.workspace == 1 &&
            current->committed && current->layout_pending) {
            current->layout_pending = false;
            if (!ControllerAvailable() || (!current->strip.Resize() && attachment == current)) Detach();
        }
        return 0;
    }
    if (message == WM_COPYDATA) {
        quickky::GuardRequest request;
        if (Decode(lparam, request) && Matches(window, wparam, request)) {
            if (request.command == quickky::GuardCommand::Detach) { Detach(); return 1; }
            if (!ControllerAvailable()) { Detach(); return 0; }
            if (attachment->identity.workspace != 2 && attachment->lease && attachment->committed &&
                (quickky::NativeTabGuard::CountTabs(window) != 1 || !attachment->strip.alive())) { Detach(); return 0; }
            if (request.command == quickky::GuardCommand::Status) {
                return (attachment->committed ? 1 : 2) |
                    (quickky::NativeTabGuard::CountTabs(window) << 8) |
                    (static_cast<LRESULT>(attachment->guard.blocked()) << 16);
            }
            if (request.command == quickky::GuardCommand::Attach) return 1;
            if (request.command == quickky::GuardCommand::Commit) return Commit() ? 1 : 0;
            if (attachment->identity.workspace == 2) return QueueNativeCommand(request);
            if (request.command == quickky::GuardCommand::Close && attachment->lease && attachment->committed) {
                SendMessageW(window, WM_CLOSE, 0, 0);
                return 1;
            }
            if (request.command == quickky::GuardCommand::Configure && attachment->lease && attachment->committed) {
                return attachment->strip.Configure(request) ? 1 : 0;
            }
            if (request.command == quickky::GuardCommand::Present && attachment->lease && attachment->committed &&
                request.placement.length == sizeof(WINDOWPLACEMENT) && request.visible <= 1) {
                const auto current = attachment;
                current->changed = true;
                if (!request.visible) {
                    current->strip.Hide(true);
                    ShowWindow(window, SW_HIDE);
                    return !IsWindowVisible(window);
                }
                if (!SetWindowPlacement(window, &request.placement)) return 0;
                if (attachment != current || !ControllerAvailable()) return 0;
                if (current->identity.workspace == 1 && !current->strip.Resize()) {
                    OutputDebugStringA("Quickky: caption Present reflow failed\n");
                    if (attachment == current) Detach();
                    return 0;
                }
                return IsWindowVisible(window) != FALSE;
            }
        }
    }
    // Parent WM_DESTROY precedes host NCDESTROY; never restore a closing root.
    if ((message == WM_DESTROY || message == WM_NCDESTROY) && attachment &&
        attachment->target == window) Detach(false);
    const auto result = DefSubclassProc(window, message, wparam, lparam);
    if (attachment && attachment->target == window && attachment->committed &&
        attachment->identity.workspace != 2 &&
        (message == WM_THEMECHANGED || message == WM_SETTINGCHANGE || message == WM_SYSCOLORCHANGE)) {
        attachment->strip.RefreshTheme();
    }
    if (attachment && attachment->target == window && attachment->committed &&
        attachment->identity.workspace != 2 &&
        (message == WM_SIZE || message == WM_DPICHANGED ||
         (attachment->identity.workspace == 1 && (message == WM_WINDOWPOSCHANGED ||
            message == WM_SHOWWINDOW || message == WM_STYLECHANGED || message == WM_DISPLAYCHANGE || message == WM_ENABLE)))) {
        const bool hiding = (message == WM_SHOWWINDOW && !wparam) ||
            (message == WM_SIZE && wparam == SIZE_MINIMIZED) ||
            (message == WM_WINDOWPOSCHANGED && lparam &&
                (reinterpret_cast<const WINDOWPOS*>(lparam)->flags & SWP_HIDEWINDOW));
        const auto current = attachment;
        if (hiding || (message == WM_ENABLE && !wparam)) {
            current->layout_pending = false;
            current->strip.Hide(true);
        } else if (current->identity.workspace == 1) {
            // WM_WINDOWPOSCHANGED can be nested inside Explorer's placement
            // stack, before its caption hit-test coordinates have caught up.
            current->strip.Hide();
            if (!current->layout_pending) {
                current->layout_pending = true;
                if (!PostMessageW(window, layout_message, 0, 0) && attachment == current) Detach();
            }
        }
        else if (!current->strip.Resize() && attachment == current) {
            char trace[80]{};
            wsprintfA(trace, "Quickky: caption window-message reflow failed message=0x%04X\n", message);
            OutputDebugStringA(trace);
            Detach();
        }
    }
    return result;
}

LRESULT CALLBACK RootProcedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam,
                               UINT_PTR, DWORD_PTR)
{
    // Win32 calls made by Configure/Resize may destroy the root reentrantly.
    // Detach clears thread ownership, but this method stack must retain its data.
    const auto lifetime = attachment;
    try { return HandleRootMessage(window, message, wparam, lparam); }
    catch (...) {
        Detach();
        return message == WM_COPYDATA ? 0 : DefSubclassProc(window, message, wparam, lparam);
    }
}

bool Attach(HWND target, WPARAM sender, const quickky::GuardRequest& request)
{
    if (attachment) return Matches(target, sender, request);
    if (request.target != reinterpret_cast<std::uint64_t>(target) ||
        GetWindowThreadProcessId(target, nullptr) != GetCurrentThreadId() ||
        InlineIsEqualGUID(request.nonce, kEmptyNonce)) return false;
    wchar_t name[128]{};
    if (!GetClassNameW(target, name, 128) || wcscmp(name, L"CabinetWClass") != 0) return false;
    DWORD sender_pid = 0;
    GetWindowThreadProcessId(reinterpret_cast<HWND>(sender), &sender_pid);
    if (!sender_pid || sender_pid != request.controller_pid) return false;
    ProcessHandle process(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                                      FALSE, sender_pid), CloseHandle);
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!process || !GetProcessTimes(process.get(), &created, &exited, &kernel, &user) ||
        ((static_cast<std::uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime)
            != request.controller_started_at) return false;

    HMODULE pinned = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&RootProcedure), &pinned)) return false;
    auto next = std::make_shared<Attachment>();
    next->target = target;
    next->sender = reinterpret_cast<HWND>(sender);
    next->nonce = request.nonce;
    next->controller = std::move(process);
    next->identity = request;
    if (request.workspace) {
        const auto lease_name = quickky::LeaseEventName(request.nonce);
        next->lease.reset(OpenEventW(SYNCHRONIZE, FALSE, lease_name.c_str()));
        if (!next->lease || WaitForSingleObject(next->lease.get(), 0) != WAIT_TIMEOUT) return false;
    }
    if (request.workspace > 3) return false;
    if (request.workspace == 2) {
        if (!native_message) native_message = RegisterWindowMessageW(L"QTabs.Native.v9");
        if (!native_message) return false;
        next->completed.reset(OpenEventW(EVENT_MODIFY_STATE, FALSE,
            (quickky::NativeMappingName(request.nonce) + L".Ready").c_str()));
        if (!next->completed) return false;
        next->input_changed.reset(OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE,
            quickky::NativeInputEventName(request.nonce).c_str()));
        if (!next->input_changed) return false;
        next->mapping.reset(OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE,
            quickky::NativeMappingName(request.nonce).c_str()));
        if (!next->mapping) return false;
        next->exchange = static_cast<quickky::NativeExchange*>(MapViewOfFile(next->mapping.get(),
            FILE_MAP_ALL_ACCESS, 0, 0, sizeof(quickky::NativeExchange)));
        if (!next->exchange) return false;
    } else if (quickky::NativeTabGuard::CountTabs(target) != 1) return false;
    if (request.workspace == 1 && !layout_message) {
        layout_message = RegisterWindowMessageW(L"QTabs.Layout.v9");
        if (!layout_message) return false;
    }
    if (GetPropW(target, kBindingProperty) || !SetPropW(target, kBindingProperty, next.get())) return false;
    if (!request.workspace) {
        if (!next->guard.Start(target)) return false;
        next->committed = true;
    }
    if (!SetWindowSubclass(target, RootProcedure, kSubclass, 0)) return false;
    next->timer = SetTimer(nullptr, 0, 500, CheckController);
    if (!next->timer) { RemoveWindowSubclass(target, RootProcedure, kSubclass); return false; }
    attachment = std::move(next);
    return true;
}

} // namespace

extern "C" __declspec(dllexport) LRESULT CALLBACK QuickkyBootstrap(int code, WPARAM wparam, LPARAM lparam)
{
    if (code >= 0) {
        const auto message = reinterpret_cast<const CWPSTRUCT*>(lparam);
        if (message && message->message == WM_COPYDATA) {
            quickky::GuardRequest request;
            if (Decode(message->lParam, request) && request.command == quickky::GuardCommand::Attach) {
                try { Attach(message->hwnd, message->wParam, request); }
                catch (...) { Detach(); }
            }
        }
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}
