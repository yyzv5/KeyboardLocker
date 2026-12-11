// https://www.unknowncheats.me/forum/c-and-c-/83707-setwindowshookex-example.html
// websocketpp/asio must come before windows.h to avoid winsock2 redefinition conflicts
#include <websocketpp/config/asio_no_tls.hpp>
#include <websocketpp/server.hpp>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <windows.h>
#include <tray.hpp>

#define DEBUG false
#define UNLOCK_STR "UNLOCK"
#define UNLOCK_LEN 6
#define DEF_PORT 5555

// resources
#define UNLOCKED_ICON 010
#define LOCKED_ICON 011
#define LOCK_SFX 020
#define UNLOCK_SFX 021

// constants
constexpr UINT WM_KL_APPLY_LOCK_STATE = WM_APP + 1;
constexpr UINT_PTR UI_APPLY_TIMER_ID = 1;
constexpr UINT HOOK_HEAL_INTERVAL_MS_LANE1 = 250;
constexpr UINT HOOK_HEAL_INTERVAL_MS_LANE2 = 350;
constexpr UINT HOOK_HEAL_INTERVAL_MS_LANE3 = 450;
constexpr UINT_PTR HOOK_HEAL_TIMER_ID = 1;
constexpr ULONGLONG UNLOCK_SEQUENCE_TIMEOUT_MS = 2000;
constexpr int KEY_STATE_SPIN_COUNT = 1000;

typedef websocketpp::server<websocketpp::config::asio> WsServer;
typedef websocketpp::connection_hdl ConnHdl;

enum ModifierKeys { Alt = 1, Control = 2, Shift = 4, Win = 8 };
enum class KeyAction { None, Lock, Unlock };

struct KeyProcessResult {
	KeyAction action = KeyAction::None;
	bool duplicate = false;
	KeyAction lastAction = KeyAction::None;
	uint64_t stamp = 0;
	uint64_t lastActionStamp = 0;
};

// globals
std::atomic<bool> initialized{false};
std::atomic<bool> lockStatus{false};
int disableStrCount = 0;
int activeModifierKeys = 0;
bool lockKeybindPressed = false;

// both hook lanes can see the same event, so key state is shared and deduplicated
std::atomic_flag keyStateLock = ATOMIC_FLAG_INIT;
uint64_t lastProcessedKeyStamp = 0;
KeyAction lastActionTaken = KeyAction::None;
uint64_t lastActionTakenStamp = 0;
ULONGLONG lastUnlockKeyTick = 0;

// hook diagnostics
std::atomic<int> hookAlive{0};
std::atomic<uint64_t> hookInstallCount{0};
std::atomic<uint64_t> hookInstallFailures{0};
std::atomic<uint64_t> hookRotations{0};
std::atomic<uint64_t> hookCallbacks{0};
std::atomic<uint64_t> hookBlocked{0};
std::atomic<uint64_t> winKeySeen{0};
std::atomic<uint64_t> gKeySeen{0};
std::atomic<uint64_t> timerMessages{0};
std::atomic<uint64_t> timerFailures{0};

// UI thread state
HWND uiWindow = nullptr;
bool uiLockStatus = false;
bool uiApplyPending = false;
bool uiPendingLockState = false;

WsServer wsServer;
std::set<ConnHdl, std::owner_less<ConnHdl>> wsClients;
std::mutex wsClientsMutex;
Tray::Tray *trayPtr;
std::shared_ptr<Tray::Label> trayTitleLabelPtr;
std::shared_ptr<Tray::Toggle> trayMainTogglePtr;
Tray::Icon unlockedIcon(LoadIcon(GetModuleHandle(nullptr), MAKEINTRESOURCE(UNLOCKED_ICON)));
Tray::Icon lockedIcon(LoadIcon(GetModuleHandle(nullptr), MAKEINTRESOURCE(LOCKED_ICON)));

void setLocked(bool);
void applyLockState(bool);
bool isWhitelistedKey(DWORD);
uint64_t makeKeyStamp(const KBDLLHOOKSTRUCT &, bool);
KeyProcessResult processKeyEvent(const KBDLLHOOKSTRUCT &, bool);
LRESULT CALLBACK keyboardHookCallback(int, WPARAM, LPARAM);

bool isWhitelistedKey(DWORD vkCode) {
	switch (vkCode) {
	case VK_VOLUME_MUTE:
	case VK_VOLUME_DOWN:
	case VK_VOLUME_UP:
	case VK_MEDIA_NEXT_TRACK:
	case VK_MEDIA_PREV_TRACK:
	case VK_MEDIA_STOP:
	case VK_MEDIA_PLAY_PAUSE:
		return true;
	default:
		return false;
	}
}

bool isModifierKey(DWORD vkCode) {
	switch (vkCode) {
	case VK_LMENU:
	case VK_RMENU:
	case VK_LCONTROL:
	case VK_RCONTROL:
	case VK_LSHIFT:
	case VK_RSHIFT:
	case VK_LWIN:
	case VK_RWIN:
		return true;
	default:
		return false;
	}
}

uint64_t makeKeyStamp(const KBDLLHOOKSTRUCT &data, bool isKeyUp) {
	return (static_cast<uint64_t>(data.time) << 32) | (static_cast<uint64_t>(data.vkCode) << 16) |
	       (static_cast<uint64_t>(data.flags) << 8) | (isKeyUp ? 1ull : 0ull);
}

// The hook callback runs on a deadline, so never block on an OS mutex here.
// The critical sections are a handful of integer updates; a bounded spin is
// enough and, if it somehow loses the race, the event is simply skipped by the
// state machine (it is still blocked/allowed correctly).
bool tryLockKeyState() {
	for (int i = 0; i < KEY_STATE_SPIN_COUNT; i++) {
		if (!keyStateLock.test_and_set(std::memory_order_acquire))
			return true;
		YieldProcessor();
	}
	return false;
}

class KeyStateGuard {
public:
	KeyStateGuard() : locked(tryLockKeyState()) {
	}
	~KeyStateGuard() {
		if (locked)
			keyStateLock.clear(std::memory_order_release);
	}

	KeyStateGuard(const KeyStateGuard &) = delete;
	KeyStateGuard &operator=(const KeyStateGuard &) = delete;

	bool owns() const {
		return locked;
	}

private:
	bool locked;
};

void resetKeyTracker() {
	KeyStateGuard guard;
	if (!guard.owns())
		return;

	disableStrCount = 0;
	activeModifierKeys = 0;
	lockKeybindPressed = false;
}

// Track unlock string and lock keybind. Must never do UI/IO work here: this runs
// inside the low-level keyboard hook, which has to return within ~300ms.
KeyProcessResult processKeyEvent(const KBDLLHOOKSTRUCT &data, bool isKeyUp) {
	KeyProcessResult result;
	result.stamp = makeKeyStamp(data, isKeyUp);

	KeyStateGuard guard;
	if (!guard.owns())
		return result;

	// With multiple hooks installed, the same event is delivered to every lane.
	// Only the first lane to see it advances the state machine.
	if (result.stamp == lastProcessedKeyStamp) {
		result.duplicate = true;
		result.lastAction = lastActionTaken;
		result.lastActionStamp = lastActionTakenStamp;
		return result;
	}
	lastProcessedKeyStamp = result.stamp;

	if (lockStatus.load()) {
		if (isKeyUp)
			return result;

		ULONGLONG now = GetTickCount64();
		if (disableStrCount > 0 && now - lastUnlockKeyTick > UNLOCK_SEQUENCE_TIMEOUT_MS)
			disableStrCount = 0;

		char keyChar = static_cast<char>(MapVirtualKey(data.vkCode, MAPVK_VK_TO_CHAR));
		if (keyChar == UNLOCK_STR[disableStrCount]) {
			disableStrCount++;
			lastUnlockKeyTick = now;

#if DEBUG
			std::cout << "Received " << keyChar << " (" << disableStrCount << "/" << UNLOCK_LEN << ") of unlock string" << std::endl;
#endif

			if (disableStrCount == UNLOCK_LEN) {
				disableStrCount = 0;
				result.action = KeyAction::Unlock;
			}
		}
		else {
			// allow the sequence to restart from its first character
			disableStrCount = (keyChar == UNLOCK_STR[0]) ? 1 : 0;
			if (disableStrCount > 0)
				lastUnlockKeyTick = now;
		}
	}
	else {
		// handle Ctrl+Alt+L to enable lock

		// update active modifier keys
		if (data.vkCode == VK_LMENU || data.vkCode == VK_RMENU) {
			if (isKeyUp)
				activeModifierKeys &= ~Alt;
			else
				activeModifierKeys |= Alt;
		}
		else if (data.vkCode == VK_LCONTROL || data.vkCode == VK_RCONTROL) {
			if (isKeyUp)
				activeModifierKeys &= ~Control;
			else
				activeModifierKeys |= Control;
		}
		else if (data.vkCode == VK_LSHIFT || data.vkCode == VK_RSHIFT) {
			if (isKeyUp)
				activeModifierKeys &= ~Shift;
			else
				activeModifierKeys |= Shift;
		}
		else if (data.vkCode == VK_LWIN || data.vkCode == VK_RWIN) {
			if (isKeyUp)
				activeModifierKeys &= ~Win;
			else
				activeModifierKeys |= Win;
		}

		// check if Ctrl+Alt+L is pressed
		if (activeModifierKeys == (Control | Alt) && data.vkCode == 'L' && !isKeyUp) {
			lockKeybindPressed = true;
		}

		// check if Ctrl+Alt+L are all released.
		// TODO this will trigger while L is still pressed if Ctrl or Alt are released first. fix this if it becomes an issue
		if (activeModifierKeys == 0 && lockKeybindPressed) {
			lockKeybindPressed = false;
			result.action = KeyAction::Lock;
		}
	}

	if (result.action != KeyAction::None) {
		lastActionTaken = result.action;
		lastActionTakenStamp = result.stamp;
	}

	return result;
}

// callback for key press. format: LowLevelKeyboardProc
LRESULT CALLBACK keyboardHookCallback(int nCode, WPARAM wParam, LPARAM lParam) {
	if (nCode != HC_ACTION)
		return CallNextHookEx(nullptr, nCode, wParam, lParam);

	DWORD message = static_cast<DWORD>(wParam);
	if (message != WM_KEYDOWN && message != WM_KEYUP && message != WM_SYSKEYDOWN && message != WM_SYSKEYUP)
		return CallNextHookEx(nullptr, nCode, wParam, lParam);

	const auto &data = *reinterpret_cast<const KBDLLHOOKSTRUCT *>(lParam);
	bool isKeyUp = message == WM_KEYUP || message == WM_SYSKEYUP;
	bool lockedAtEntry = lockStatus.load();
	bool whitelisted = isWhitelistedKey(data.vkCode);

	hookCallbacks.fetch_add(1, std::memory_order_relaxed);
	if (!isKeyUp) {
		if (data.vkCode == VK_LWIN || data.vkCode == VK_RWIN)
			winKeySeen.fetch_add(1, std::memory_order_relaxed);
		else if (data.vkCode == 'G')
			gKeySeen.fetch_add(1, std::memory_order_relaxed);
	}

	if (!(lockedAtEntry && whitelisted)) {
		KeyProcessResult result = processKeyEvent(data, isKeyUp);

		if (result.action == KeyAction::Lock) {
			setLocked(true);
			// let the key that completed the keybind through so modifiers are released normally
			return CallNextHookEx(nullptr, nCode, wParam, lParam);
		}

		if (result.action == KeyAction::Unlock) {
			setLocked(false);
			// swallow the final key of the unlock sequence
			hookBlocked.fetch_add(1, std::memory_order_relaxed);
			return 1;
		}

		// the other hook lane may already have handled this exact event
		if (result.duplicate && result.lastActionStamp == result.stamp) {
			if (result.lastAction == KeyAction::Lock)
				return CallNextHookEx(nullptr, nCode, wParam, lParam);
			if (result.lastAction == KeyAction::Unlock) {
				hookBlocked.fetch_add(1, std::memory_order_relaxed);
				return 1;
			}
		}
	}

	if (lockedAtEntry && !whitelisted) {
		// always let modifier key-ups through; blocking them leaves the system
		// believing Ctrl/Alt/Shift/Win are still held, which turns later leaked
		// keys into shortcuts and makes the lock look much less reliable
		if (isKeyUp && isModifierKey(data.vkCode))
			return CallNextHookEx(nullptr, nCode, wParam, lParam);

		hookBlocked.fetch_add(1, std::memory_order_relaxed);
		return 1;
	}

	return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

// enable or disable keyboard locking
void setLocked(bool lockKeyboard) {
	bool previous = lockStatus.exchange(lockKeyboard);
	if (previous == lockKeyboard)
		return;

	resetKeyTracker();

	// UI, sound and menu work must not run inside a hook callback, so hand it
	// off to the main thread. The lock itself is already effective above.
	if (uiWindow != nullptr)
		PostMessageW(uiWindow, WM_KL_APPLY_LOCK_STATE, lockKeyboard ? 1 : 0, 0);

	if (!initialized.load())
		return;

	bool locked = lockKeyboard;
	try {
		asio::post(wsServer.get_io_service(), [locked]() {
			std::lock_guard<std::mutex> guard(wsClientsMutex);
			std::string message = locked ? "locked" : "unlocked";
			for (auto &hdl : wsClients) {
				try {
					wsServer.send(hdl, message, websocketpp::frame::opcode::text);
				}
				catch (...) {
				}
			}
		});
	}
	catch (...) {
	}

#if DEBUG
	std::cout << "Keyboard lock " << (lockKeyboard ? "enabled" : "disabled") << std::endl;
#endif
}

bool isMenuMode() {
	GUITHREADINFO info{};
	info.cbSize = sizeof(info);
	if (!GetGUIThreadInfo(GetCurrentThreadId(), &info))
		return false;
	return (info.flags & GUI_INMENUMODE) != 0;
}

// runs on the main thread only
void applyLockState(bool lockKeyboard) {
	// rebuilding the tray menu while it is being displayed is not safe
	if (uiWindow != nullptr && isMenuMode()) {
		uiApplyPending = true;
		uiPendingLockState = lockKeyboard;
		SetTimer(uiWindow, UI_APPLY_TIMER_ID, 100, nullptr);
		return;
	}

	uiApplyPending = false;
	if (uiWindow != nullptr)
		KillTimer(uiWindow, UI_APPLY_TIMER_ID);

	// update tray icon
	trayPtr->setIcon(lockKeyboard ? lockedIcon : unlockedIcon);
	trayPtr->setTooltip(lockKeyboard ? "Keyboard Locked" : "Keyboard Unlocked");
	trayTitleLabelPtr.get()->setText(lockKeyboard ? "Locked: Type \"UNLOCK\" to Unlock" : "Unlocked: Ctrl+Alt+L to Lock");
	trayMainTogglePtr.get()->setToggledNoCallback(lockKeyboard);

	if (uiLockStatus == lockKeyboard)
		return;

	uiLockStatus = lockKeyboard;
	// play SFX
	// TODO sound doesn't play when on bluetooth after no other sound has played for ~15s - playing other sound then playing this sound works
	PlaySound(MAKEINTRESOURCE(lockKeyboard ? LOCK_SFX : UNLOCK_SFX), GetModuleHandle(nullptr), SND_RESOURCE | SND_ASYNC);
}

LRESULT CALLBACK uiWindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
	if (message == WM_KL_APPLY_LOCK_STATE) {
		applyLockState(wParam != 0);
		return 0;
	}

	if (message == WM_TIMER && wParam == UI_APPLY_TIMER_ID) {
		KillTimer(hwnd, UI_APPLY_TIMER_ID);
		if (uiApplyPending)
			applyLockState(uiPendingLockState);
		return 0;
	}

	return DefWindowProcW(hwnd, message, wParam, lParam);
}

void createUiWindow() {
	WNDCLASSEXW windowClass{};
	windowClass.cbSize = sizeof(windowClass);
	windowClass.lpfnWndProc = uiWindowProc;
	windowClass.hInstance = GetModuleHandleW(nullptr);
	windowClass.lpszClassName = L"KeyboardLockerUiWindow";

	RegisterClassExW(&windowClass);
	uiWindow = CreateWindowExW(0, windowClass.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, windowClass.hInstance, nullptr);
}

// A dedicated message-loop thread whose only job is to own a WH_KEYBOARD_LL
// hook. The callback stays minimal so Windows' LowLevelHooksTimeout (~300ms)
// is never hit; if a hook is silently removed anyway, the timer reinstalls it.
class HookLane {
public:
	~HookLane() {
		stop();
	}

	void start(UINT healIntervalMs) {
		this->healIntervalMs = healIntervalMs;

		std::promise<DWORD> ready;
		std::future<DWORD> readyFuture = ready.get_future();
		thread = std::thread([this, &ready]() { run(ready); });
		threadId = readyFuture.get();
	}

	void stop() {
		if (!thread.joinable())
			return;

		PostThreadMessageW(threadId, WM_QUIT, 0, 0);
		thread.join();
	}

private:
	void run(std::promise<DWORD> &ready) {
		MSG message;
		PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

		threadId = GetCurrentThreadId();
		ready.set_value(threadId);

		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

		installHook();
		timerId = SetTimer(nullptr, HOOK_HEAL_TIMER_ID, healIntervalMs, nullptr);
		if (timerId == 0)
			timerFailures.fetch_add(1, std::memory_order_relaxed);

		while (GetMessageW(&message, nullptr, 0, 0) > 0) {
			// SetTimer(NULL, ...) returns a generated timer ID, not necessarily
			// the requested one. This thread owns no other timers, so any
			// WM_TIMER is ours.
			if (message.message == WM_TIMER) {
				timerMessages.fetch_add(1, std::memory_order_relaxed);
				rotateHook();
				continue;
			}

			TranslateMessage(&message);
			DispatchMessageW(&message);
		}

		KillTimer(nullptr, timerId);
		if (hook != nullptr) {
			UnhookWindowsHookEx(hook);
			hook = nullptr;
			hookAlive.fetch_sub(1, std::memory_order_relaxed);
		}
	}

	void installHook() {
		hook = SetWindowsHookExW(WH_KEYBOARD_LL, keyboardHookCallback, nullptr, 0);
		if (hook != nullptr) {
			hookInstallCount.fetch_add(1, std::memory_order_relaxed);
			hookAlive.fetch_add(1, std::memory_order_relaxed);
		}
		else {
			hookInstallFailures.fetch_add(1, std::memory_order_relaxed);
		}
	}

	// install the replacement first so there is never a moment without a hook
	void rotateHook() {
		hookRotations.fetch_add(1, std::memory_order_relaxed);

		HHOOK newHook = SetWindowsHookExW(WH_KEYBOARD_LL, keyboardHookCallback, nullptr, 0);
		if (newHook == nullptr) {
			hookInstallFailures.fetch_add(1, std::memory_order_relaxed);
			return;
		}

		hookInstallCount.fetch_add(1, std::memory_order_relaxed);
		hookAlive.fetch_add(1, std::memory_order_relaxed);

		HHOOK oldHook = hook;
		hook = newHook;
		if (oldHook != nullptr) {
			UnhookWindowsHookEx(oldHook);
			hookAlive.fetch_sub(1, std::memory_order_relaxed);
		}
	}

	std::thread thread;
	DWORD threadId = 0;
	HHOOK hook = nullptr;
	UINT_PTR timerId = 0;
	UINT healIntervalMs = 0;
};

void doExit() {
	trayPtr->exit();
}

int main(int argc, char **argv) {

	// parse args until -p or --port is found, then read next arg as port number
	int port = DEF_PORT;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--port") == 0) {
			if (i + 1 < argc) {
				port = atoi(argv[i + 1]);
			}
			break;
		}
	}

	// configure WebSocket server (handlers only — listening starts after tray is ready)
	wsServer.clear_access_channels(websocketpp::log::alevel::all);
	wsServer.clear_error_channels(websocketpp::log::elevel::all);
	wsServer.init_asio();
	wsServer.set_reuse_addr(true);
	wsServer.set_open_handler([](ConnHdl hdl) {
		std::lock_guard<std::mutex> guard(wsClientsMutex);
		wsClients.insert(hdl);
		try {
			wsServer.send(hdl, lockStatus.load() ? "locked" : "unlocked", websocketpp::frame::opcode::text);
		}
		catch (...) {
		}
	});
	wsServer.set_close_handler([](ConnHdl hdl) {
		std::lock_guard<std::mutex> guard(wsClientsMutex);
		wsClients.erase(hdl);
	});
	wsServer.set_message_handler([](ConnHdl hdl, WsServer::message_ptr msg) {
		std::string cmd = msg->get_payload();
		if (cmd == "lock")
			setLocked(true);
		else if (cmd == "unlock")
			setLocked(false);
		else if (cmd == "toggle")
			setLocked(!lockStatus.load());
		else if (cmd == "status") {
			std::string status = "{\"locked\":";
			status += lockStatus.load() ? "true" : "false";
			status += ",\"hooks\":" + std::to_string(hookAlive.load());
			status += ",\"installs\":" + std::to_string(hookInstallCount.load());
			status += ",\"installFailures\":" + std::to_string(hookInstallFailures.load());
			status += ",\"rotations\":" + std::to_string(hookRotations.load());
			status += ",\"callbacks\":" + std::to_string(hookCallbacks.load());
			status += ",\"blocked\":" + std::to_string(hookBlocked.load());
			status += ",\"winKeySeen\":" + std::to_string(winKeySeen.load());
			status += ",\"gKeySeen\":" + std::to_string(gKeySeen.load());
			status += ",\"timerMessages\":" + std::to_string(timerMessages.load());
			status += ",\"timerFailures\":" + std::to_string(timerFailures.load());
			status += "}";

			try {
				wsServer.send(hdl, status, websocketpp::frame::opcode::text);
			}
			catch (...) {
			}
		}
	});

	Tray::Tray tray("Keyboard Locker", unlockedIcon);
	trayPtr = &tray;

	// set up tray app
	trayTitleLabelPtr = tray.addEntry(Tray::Label("Keyboard Locker"));
	tray.addEntry(Tray::Separator());
	trayMainTogglePtr = tray.addEntry(Tray::Toggle("Keyboard Lock", false, setLocked));
	tray.addEntry(Tray::Button("Exit", doExit));
	trayMainTogglePtr->setDefault();

	createUiWindow();
	applyLockState(false);

	// start WebSocket server now that tray and state are fully initialized
	initialized = true;
	wsServer.listen(port);
	wsServer.start_accept();

#if DEBUG
	std::cout << "WebSocket server listening on port " << port << std::endl;
#endif

	std::thread wsThread([]() { wsServer.run(); });
	wsThread.detach();

	// start the hook lanes; each one is a backup for the others
	HookLane hookLane1;
	HookLane hookLane2;
	HookLane hookLane3;
	hookLane1.start(HOOK_HEAL_INTERVAL_MS_LANE1);
	hookLane2.start(HOOK_HEAL_INTERVAL_MS_LANE2);
	hookLane3.start(HOOK_HEAL_INTERVAL_MS_LANE3);

	// run the UI message loop ourselves: traypp's run() filters messages to its
	// own window, which would leave our UI-dispatch window unserviced
	MSG message;
	while (GetMessageW(&message, nullptr, 0, 0) > 0) {
		TranslateMessage(&message);
		DispatchMessageW(&message);
	}

	// clean up
	hookLane1.stop();
	hookLane2.stop();
	hookLane3.stop();

	wsServer.stop_listening();
	wsServer.stop();

#if DEBUG
	// print exiting
	std::cout << "Exiting" << std::endl;
#endif

	return 0;
}

// GUI-subsystem entry point (CMake builds the target with WIN32). Forwarding to
// main keeps a single implementation while still allowing console builds.
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
	return main(__argc, __argv);
}
