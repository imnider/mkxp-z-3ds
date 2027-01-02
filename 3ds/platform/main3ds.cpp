// SPDX-License-Identifier: GPL-2.0-or-later
// mkxp-z-3ds: program entry for the Nintendo 3DS (replaces src/main.cpp in the 3DS build).
//
// Layout as upstream: the main thread reads the configuration, starts the RGSS thread (Ruby,
// game scripts, graphics) and then runs the event loop (EventThread::process: buttons, APT).
// Differences:
// - The RGSS thread is a libctru thread with a 1 MiB stack (Ruby needs about 950 KiB, rmxp3ds
//   NOTES "Hardware run 1"); its size is passed to Ruby (rb3ds_main_stack_size) for the stack
//   overflow check. It runs one priority level below the main thread on the same core, so input
//   is read as soon as a vertical blank arrives.
// - The game directory is argv[1] if given (3dslink / homebrew launcher arguments), otherwise
//   chosen by the game picker (gamepicker.h: sdmc:/portal-xp/games/<name>/ and
//   sdmc:/portal-xp/game). Config (mkxp.json) and Game.ini are read from there, as upstream.
// - No window, OpenGL context or OpenAL device: the GL function table is the 3DS one (gl3ds.cpp).
// - stderr goes to sdmc:/portal-xp/mkxp-stderr.txt (Ruby errors, Debug() output).
#define SDL_MAIN_HANDLED // our own main(); SDL_main.h would rename it
#include <3ds.h>
#include <SDL.h>
#include <SDL_image.h>
#include <SDL_ttf.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <string>

#include "binding.h"
#include "config.h"
#include "debugwriter.h"
#include "eventthread.h"
#include "exception.h"
#include "gl-fun.h"
#include "exitwatch.h"
#include "gamepicker.h"
#include "gl3ds.h"
#include "keybindings.h"
#include "rb3ds.h"
#include "remote3ds.h"
#include "sharedstate.h"

// libctru: size of the main thread's stack (the event loop needs little).
extern "C" {
u32 __stacksize__ = 256 * 1024;
// Linear memory (textures, vertices, sound); the heap gets the rest, 75 MB on a New 3DS. libctru's
// default of 32 MB is not enough for an Essentials battle with the bag open.
u32 __ctru_linear_heap_size = 40 * 1024 * 1024;
}

namespace {
const size_t RGSS_STACK_SIZE = 1024 * 1024;
const char *const STDERR_FILE = "sdmc:/portal-xp/mkxp-stderr.txt";
const char *const STDERR_PREVIOUS = "sdmc:/portal-xp/mkxp-stderr-previous.txt"; // the run before this one

const s64 EXIT_WATCHDOG_S = 8;
const char *volatile exitStage = "running";
bool watchdogStarted = false;

// Ends the process when the shutdown takes longer than EXIT_WATCHDOG_S (see exitwatch.h). Runs
// above the main thread's priority so that a busy main or RGSS thread cannot delay it.
void watchdogFun(void *) {
	svcSleepThread(EXIT_WATCHDOG_S * 1000 * 1000 * 1000LL);
	fprintf(stderr, "exit: watchdog: still at \"%s\" after %d s, process ended\n", exitStage, (int)EXIT_WATCHDOG_S);
	fflush(stderr);
	svcExitProcess();
}

void startWatchdog() {
	if (watchdogStarted) return;
	watchdogStarted = true;
	s32 prio = 0x30;
	svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
	if (!threadCreate(watchdogFun, nullptr, 8 * 1024, std::max<s32>(0x18, prio - 2), -2, true))
		fprintf(stderr, "exit: cannot start the watchdog\n");
}

// Where the game saves (System.data_directory): sdmc:/portal-xp/saves/<game folder>, apart from the
// game so that replacing its folder keeps the saves. SDL's default is sdmc:/3ds/<title>/. No slash at
// the end, because games append "/Game.rxdata".
std::string saveDirectory(std::string gameDir) {
	while (!gameDir.empty() && gameDir.back() == '/') gameDir.pop_back();
	std::string dir = "sdmc:/portal-xp/saves";
	mkdir("sdmc:/portal-xp", 0777);
	mkdir(dir.c_str(), 0777);
	dir += "/" + gameDir.substr(gameDir.find_last_of("/:") + 1);
	if (mkdir(dir.c_str(), 0777) != 0 && errno != EEXIST)
		fprintf(stderr, "cannot create %s: %s\n", dir.c_str(), strerror(errno));
	return dir;
}

// RGSS thread: GL table, shared state (filesystem, graphics, input, audio, fonts), then the
// script binding (Ruby). Errors before the scripts run end up in rgssErrorMsg.
void rgssThreadFun(void *userdata) {
	RGSSThreadData *threadData = static_cast<RGSSThreadData *>(userdata);
	rb3ds_main_stack_size = RGSS_STACK_SIZE;
	initGLFunctions();
	try {
		SharedState::initInstance(threadData);
	} catch (const Exception &exc) {
		threadData->rgssErrorMsg = exc.msg;
		threadData->rqTermAck.set();
		return;
	}
	scriptBinding->execute();
	portalxpExitStep("scripts ended");
	threadData->rqTermAck.set();
	SharedState::finiInstance();
	portalxpExitStep("shared state finished");
}
} // namespace

void portalxpExitStep(const char *step) {
	exitStage = step;
	fprintf(stderr, "exit: %s\n", step);
	fflush(stderr);
}

void portalxpCloseRequested() {
	if (watchdogStarted) return;
	portalxpExitStep("close requested by the system");
	startWatchdog();
}

int main(int argc, char *argv[]) {
	osSetSpeedupEnable(true);
	gfxInitDefault();
	PrintConsole bottom;
	consoleInit(GFX_BOTTOM, &bottom);
	mkdir("sdmc:/portal-xp", 0777);
	// Always the SD card, never the 3dslink host: libctru's connect blocks, so a PC that does not
	// answer left the console on a black screen that ignored HOME.
	remove(STDERR_PREVIOUS);
	rename(STDERR_FILE, STDERR_PREVIOUS);
	if (freopen(STDERR_FILE, "w", stderr)) setvbuf(stderr, nullptr, _IONBF, 0);

	int status = 0;
	bool stuck = false;
	bool left = false; // the user left the game picker: exit without an error screen
	std::string error;
	std::string argv0; // outlives the RGSS thread (stuck case: until the process ends)
	std::string gameDirStr =
	    (argc > 1 && argv[1] && argv[1][0]) ? std::string(argv[1]) : portalxpPickGame(error);
	const char *gameDir = gameDirStr.c_str();
	if (gameDirStr.empty() && error.empty()) left = true;
	if (!left && error.empty()) printf("mkxp-z-3ds %s\ngame: %s\n", MKXPZ_VERSION, gameDir);
	if (left || !error.empty()) {
		// nothing to start
	} else if (chdir(gameDir) != 0) {
		error = std::string("cannot enter the game directory ") + gameDir;
	}

	if (!left && error.empty()) portalxpRemoteStart(gameDirStr);

	SDL_SetMainReady();
	if (!left && error.empty() && SDL_Init(SDL_INIT_TIMER) < 0) error = std::string("SDL_Init: ") + SDL_GetError();

	if (!left && error.empty()) {
		// Config::read only looks at argv[1..] for "debug"/"test"/"btest"; the game directory
		// argument is handled above.
		// argv[0] must be a path: PhysFS derives its base directory from it. Loaders that start
		// the app without arguments (Azahar, some launchers) get one inside the game directory.
		argv0 = (argc > 0 && argv[0] && strchr(argv[0], '/')) ? argv[0] : std::string(gameDir) + "/mkxp-z.3dsx";
		char *configArgv[] = {&argv0[0], nullptr};
		// Heap objects: if the RGSS thread does not stop, it still uses them, so they are leaked
		// rather than destroyed under it (the process ends right after the error screen).
		Config *conf = new Config;
		try {
			conf->read(1, configArgv);
		} catch (const Exception &exc) {
			error = exc.msg;
		}
		conf->customDataPath = portalxpRemoteSaves(saveDirectory(gameDirStr));
		// The game is drawn at its own size if that is at most 512 wide, and made smaller once, at the end (gl3ds.cpp).
		// Larger screens would need buffers of 1024x512, 2 MB each of the 6 MB of video memory: mkxp-z's Hires mode
		// scales the screen buffers by framebufferScalingFactor (bitmaps keep their size, hook in bitmap.cpp).
		conf->enableHires = true;
		if (conf->framebufferScalingFactor == 1.0) {
			conf->fitScreenBuffers = true; // again when the game changes its size
			conf->framebufferScalingFactor = Config::screenBufferFactor(640); // RGSS1 starts with 640x480
		}
		EventThread *eventThread = nullptr;
		RGSSThreadData *rtData = nullptr;
		if (error.empty()) {
			IMG_Init(IMG_INIT_PNG | IMG_INIT_JPG);
			TTF_Init();
			eventThread = new EventThread;
			rtData = new RGSSThreadData(eventThread, configArgv[0], nullptr, nullptr, 60, 1, *conf, nullptr);
			rtData->windowSizeMsg.post(Vec2i(GL3DS_SCREEN_W, GL3DS_SCREEN_H));
			rtData->drawableSizeMsg.post(Vec2i(GL3DS_SCREEN_W, GL3DS_SCREEN_H));
			rtData->bindingUpdateMsg.post(loadBindings(*conf));

			s32 prio = 0x30;
			svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
			Thread rgss = threadCreate(rgssThreadFun, rtData, RGSS_STACK_SIZE, prio + 1, -2, false);
			if (!rgss) {
				error = "cannot create the RGSS thread";
			} else {
				eventThread->process(*rtData);
				rtData->rqTerm.set();
				portalxpExitStep("waiting for the RGSS thread");
				// Wait up to 10 s for the RGSS thread to acknowledge (as upstream).
				for (int i = 0; i < 1000 && !rtData->rqTermAck; ++i) svcSleepThread(10 * 1000 * 1000LL);
				if (rtData->rqTermAck) {
					threadJoin(rgss, U64_MAX);
					portalxpExitStep("RGSS thread joined");
					threadFree(rgss);
				} else {
					error = "the RGSS script seems to be stuck";
					stuck = true;
				}
				// Initialisation error or uncaught Ruby error (set in showExc)
				if (error.empty()) error = rtData->rgssErrorMsg;
			}
		}
		if (!stuck) {
			delete rtData;
			delete eventThread;
			delete conf;
			TTF_Quit();
			IMG_Quit();
			SDL_Quit();
		}
	}

	if (!error.empty()) {
		fprintf(stderr, "mkxp-z-3ds: %s\n", error.c_str());
		printf("\n%s\n\nPress START to exit.\n", error.c_str());
		bool autoexit = access("sdmc:/portal-xp/test/autoexit", F_OK) == 0;
		for (int frame = 0; aptMainLoop() && !(autoexit && frame > 180); ++frame) {
			gl3dsAptResumed(); // releases rendering paused for HOME/sleep (nothing renders any more)
			hidScanInput();
			if (((hidKeysDown() | portalxpRemoteKeys()) & KEY_START) || portalxpRemoteQuit()) break;
			gfxFlushBuffers(); // the console writes to the cached framebuffer
			gspWaitForVBlank();
		}
		status = 1;
	}
	// A stuck RGSS thread still uses everything below: end the process without tearing down.
	if (stuck) svcExitProcess();

	portalxpRemoteStop();
	startWatchdog(); // also when the game ended by itself: the teardown below must not hang
	portalxpExitStep("ending citro3d");
	if (!gl3dsShutdown()) portalxpExitStep("GPU still busy after 2 s: citro3d left as it is");
	portalxpExitStep("gfxExit");
	gfxExit();
	// The last line in sdmc:/portal-xp/mkxp-stderr.txt when the teardown finished (also when closed
	// from the HOME Menu). Otherwise the last "exit:" line names the step that did not finish.
	portalxpExitStep("clean shutdown");
	return status;
}
