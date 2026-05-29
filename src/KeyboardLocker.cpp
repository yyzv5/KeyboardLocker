// https://www.unknowncheats.me/forum/c-and-c-/83707-setwindowshookex-example.html
// websocketpp/asio must come before windows.h to avoid winsock2 redefinition conflicts
#include <websocketpp/config/asio_no_tls.hpp>
#include <websocketpp/server.hpp>
#include <iostream>
#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>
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
std::vector<int> KEY_WHITELIST = {
    VK_VOLUME_MUTE, VK_VOLUME_DOWN, VK_VOLUME_UP, VK_MEDIA_NEXT_TRACK, VK_MEDIA_PREV_TRACK, VK_MEDIA_STOP, VK_MEDIA_PLAY_PAUSE};

typedef websocketpp::server<websocketpp::config::asio> WsServer;
typedef websocketpp::connection_hdl ConnHdl;

// globals
bool running = true;
HHOOK hook = NULL;
std::atomic<bool> initialized{false};
std::atomic<bool> lockStatus{false};
int disableStrCount = 0;
int activeModifierKeys = 0;
bool lockKeybindPressed = false;
WsServer wsServer;
std::set<ConnHdl, std::owner_less<ConnHdl>> wsClients;
std::mutex wsClientsMutex;
Tray::Tray *trayPtr;
std::shared_ptr<Tray::Label> trayTitleLabelPtr;
std::shared_ptr<Tray::Toggle> trayMainTogglePtr;
Tray::Icon unlockedIcon(LoadIcon(GetModuleHandle(nullptr), MAKEINTRESOURCE(UNLOCKED_ICON)));
Tray::Icon lockedIcon(LoadIcon(GetModuleHandle(nullptr), MAKEINTRESOURCE(LOCKED_ICON)));

enum ModifierKeys { Alt = 1, Control = 2, Shift = 4, Win = 8 };

void setLocked(bool);

// callback for key press. format: LowLevelKeyboardProc
LRESULT CALLBACK keyboardHookCallback(int nCode, WPARAM wParam, LPARAM lParam) {

	if (nCode != HC_ACTION)
		return CallNextHookEx(hook, nCode, wParam, lParam);

	auto &data = *(PKBDLLHOOKSTRUCT)lParam;
	bool isKeyUp = wParam == WM_KEYUP || wParam == WM_SYSKEYUP;
	bool blockKey = lockStatus;
	char keyChar = MapVirtualKey(data.vkCode, MAPVK_VK_TO_CHAR);

	if (blockKey) {
		// check if data.vkCode is in whitelist using find
		if (std::find(KEY_WHITELIST.begin(), KEY_WHITELIST.end(), data.vkCode) != KEY_WHITELIST.end()) {
#if DEBUG
			std::cout << "Key " << data.vkCode << (isKeyUp ? "UP" : "DOWN") << " allowed due to being on whitelist" << std::endl;
#endif
			blockKey = false;
		}
	}

	if (blockKey) {
		if (!isKeyUp) {
			if (keyChar == UNLOCK_STR[disableStrCount]) {

				disableStrCount++;

#if DEBUG
				std::cout << "Received " << keyChar << " (" << disableStrCount << "/" << UNLOCK_LEN << ") of unlock string" << std::endl;
#endif

				if (disableStrCount == UNLOCK_LEN) {
					setLocked(false);
					disableStrCount = 0;
				}
			}
			else {
				disableStrCount = 0;
			}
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
			setLocked(true);
		}
	}

	return blockKey ? 1 : CallNextHookEx(hook, nCode, wParam, lParam);
}

// enable or disable keyboard locking
void setLocked(bool lockKeyboard) {

	bool changed = lockStatus != lockKeyboard;
	lockStatus = lockKeyboard;

	// update tray icon
	trayPtr->setIcon(lockStatus ? lockedIcon : unlockedIcon);
	trayPtr->setTooltip(lockStatus ? "Keyboard Locked" : "Keyboard Unlocked");
	trayTitleLabelPtr.get()->setText(lockStatus ? "Locked: Type \"UNLOCK\" to Unlock" : "Unlocked: Ctrl+Alt+L to Lock");
	trayMainTogglePtr.get()->setToggledNoCallback(lockStatus);

	if (changed) {
		// play SFX
		// TODO sound doesn't play when on bluetooth after no other sound has played for ~15s - playing other sound then playing this sound works
		PlaySound(MAKEINTRESOURCE(lockStatus ? LOCK_SFX : UNLOCK_SFX), GetModuleHandle(nullptr), SND_RESOURCE | SND_ASYNC);
	}

	if (changed && initialized) {
		bool locked = lockStatus.load();
		asio::post(wsServer.get_io_service(), [locked]() {
			std::lock_guard<std::mutex> guard(wsClientsMutex);
			std::string msg = locked ? "locked" : "unlocked";
			for (auto &hdl : wsClients) {
				try {
					wsServer.send(hdl, msg, websocketpp::frame::opcode::text);
				}
				catch (...) {
				}
			}
		});
	}

#if DEBUG
	std::cout << "Keyboard lock " << (lockStatus ? "enabled" : "disabled") << std::endl;
#endif
}

void doExit() {
	trayPtr->exit();
	running = false;
}

int main(int argc, char **argv) {

	ShowWindow(GetConsoleWindow(), SW_HIDE);

	// set up keyboard hook
	hook = SetWindowsHookEx(WH_KEYBOARD_LL, keyboardHookCallback, NULL, 0);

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
	});

	Tray::Tray tray("Keyboard Locker", unlockedIcon);
	trayPtr = &tray;

	// set up tray app
	trayTitleLabelPtr = tray.addEntry(Tray::Label("Keyboard Locker"));
	tray.addEntry(Tray::Separator());
	trayMainTogglePtr = tray.addEntry(Tray::Toggle("Keyboard Lock", false, setLocked));
	tray.addEntry(Tray::Button("Exit", doExit));
	trayMainTogglePtr->setDefault();
	setLocked(false);

	// start WebSocket server now that tray and state are fully initialized
	initialized = true;
	wsServer.listen(port);
	wsServer.start_accept();

#if DEBUG
	std::cout << "WebSocket server listening on port " << port << std::endl;
#endif

	std::thread wsThread([]() { wsServer.run(); });
	wsThread.detach();

	// run tray event loop; blocks until exit
	tray.run();

	// clean up
	wsServer.stop_listening();
	wsServer.stop();
	UnhookWindowsHookEx(hook);

#if DEBUG
	// print exiting
	std::cout << "Exiting" << std::endl;
#endif

	return 0;
}