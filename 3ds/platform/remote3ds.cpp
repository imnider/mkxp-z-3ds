// SPDX-License-Identifier: GPL-2.0-or-later
// mkxp-z-3ds: remote control for tests (see remote3ds.h). TCP port 5050, one client at a time.
//
// The console greets with "PORTALXP-REMOTE 1 NONCE". The client answers "AUTH H", H = HMAC-SHA256 of the
// nonce with the text in sdmc:/portal-xp/remote.key, in hexadecimal. After that each request is one line, and
// each answer is "OK LENGTH" and that many bytes, or "ERR TEXT". Nothing is encrypted: for home networks.
//   PING                 version and game directory
//   KEYS MASK MS         holds buttons (KEY_* of libctru) for a time at most; the next KEYS replaces them
//   SHOT top|bottom      "WIDTH HEIGHT BYTES\n" and the pixels of the screen, as they are in memory
//   GET PATH             a file under sdmc:/portal-xp/
//   PUT PATH LENGTH      writes one (the bytes follow); never under saves/
//   PUTZ PATH LENGTH     the same, the bytes are a zlib stream
//   SAY TEXT             a line for a script of the game, and its reply
//   RESTART PATH         closes this app and starts PATH (a .3dsx) with the same game
//   QUIT                 closes the app
//
// The thread runs on the third core of a New 3DS, away from the game, and sleeps nearly all the time.
#include "remote3ds.h"

#include <3ds.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <mbedtls/md.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>

namespace {
const int PORT = 5050;
const size_t SOC_BYTES = 0x40000;
const int IDLE_MS = 30 * 1000; // a silent client is gone
const int REPLY_MS = 60 * 1000;
const char *const KEY_FILE = "sdmc:/portal-xp/remote.key";
const char *const ROOT = "sdmc:/portal-xp/";
const char *const SAVES = "sdmc:/portal-xp/saves/";

Thread thread;
u32 *socBuffer;
volatile bool stopping, quit;
volatile u32 heldKeys;
volatile u64 heldUntil;
std::string key, game;
char chunk[64 * 1024];
char unpacked[64 * 1024];
bool exclusive;

LightLock textLock;
std::string message, reply;
bool hasMessage, hasReply;

struct Lock {
	Lock() { LightLock_Lock(&textLock); }
	~Lock() { LightLock_Unlock(&textLock); }
};

bool ready(int fd, short events, int ms) {
	for (u64 end = osGetTime() + ms; !stopping;) {
		struct pollfd p = {fd, events, 0};
		const int n = poll(&p, 1, 0);
		if (n < 0) return false;
		if (n > 0) return (p.revents & events) != 0;
		if (osGetTime() >= end) return false;
		svcSleepThread(1000 * 1000LL); // poll with a timeout keeps the soc service busy for everyone
	}
	return false;
}

bool sendAll(int fd, const void *data, size_t size) {
	const char *at = static_cast<const char *>(data);
	while (size) {
		const ssize_t n = send(fd, at, std::min(size, sizeof chunk), 0);
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			if (!ready(fd, POLLOUT, IDLE_MS)) return false;
			continue;
		}
		if (n <= 0) return false;
		at += n;
		size -= n;
	}
	return true;
}

ssize_t receive(int fd, void *out, size_t size) {
	for (;;) {
		const ssize_t n = recv(fd, out, size, 0); // does not block
		if (n > 0) return n;
		if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) return -1;
		if (!ready(fd, POLLIN, IDLE_MS)) return -1;
	}
}

bool readLine(int fd, std::string &line) {
	line.clear();
	for (char c; line.size() < 1024;) {
		if (receive(fd, &c, 1) != 1) return false;
		if (c == '\n') return true;
		if (c != '\r') line += c;
	}
	return false;
}

bool ok(int fd, const void *data, size_t size) {
	char head[32];
	const int n = snprintf(head, sizeof head, "OK %u\n", (unsigned)size);
	return sendAll(fd, head, n) && sendAll(fd, data, size);
}
bool ok(int fd, const std::string &text = "") { return ok(fd, text.data(), text.size()); }
bool failed(int fd, const std::string &why) { return sendAll(fd, ("ERR " + why + "\n").data(), why.size() + 5); }

std::string hex(const u8 *data, size_t size) {
	std::string out;
	char two[3];
	for (size_t i = 0; i < size; i++) {
		snprintf(two, sizeof two, "%02x", data[i]);
		out += two;
	}
	return out;
}

bool authenticate(int fd) {
	u8 random[16], mac[32];
	if (R_FAILED(psInit())) return false;
	const Result rc = PS_GenerateRandomBytes(random, sizeof random);
	psExit();
	if (R_FAILED(rc)) return false;
	const std::string nonce = hex(random, sizeof random);
	const std::string hello = "PORTALXP-REMOTE 1 " + nonce + "\n";
	std::string line;
	if (!sendAll(fd, hello.data(), hello.size()) || !readLine(fd, line)) return false;
	mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), (const u8 *)key.data(), key.size(),
	                (const u8 *)nonce.data(), nonce.size(), mac);
	const std::string want = "AUTH " + hex(mac, sizeof mac);
	unsigned different = line.size() != want.size();
	for (size_t i = 0; i < std::min(line.size(), want.size()); i++) different |= line[i] ^ want[i];
	if (different) {
		svcSleepThread(1000 * 1000 * 1000LL);
		failed(fd, "wrong key");
		return false;
	}
	return ok(fd);
}

bool allowed(const std::string &path, bool write) {
	if (path.compare(0, strlen(ROOT), ROOT) != 0) return false;
	// One spelling for each file: the card ignores case, and dots and spaces at the end of a name
	for (const char *odd : {"..", "//", "/.", "./", " /", "\\", "~"})
		if (path.find(odd, 6) != std::string::npos) return false;
	if (path.back() == '.' || path.back() == ' ') return false;
	if (strcasecmp(path.c_str(), KEY_FILE) == 0) return false;
	return !write || strncasecmp(path.c_str(), SAVES, strlen(SAVES)) != 0;
}

bool sendFile(int fd, const std::string &path) {
	FILE *f = fopen(path.c_str(), "rb");
	if (!f) return failed(fd, "cannot open it");
	struct stat st;
	if (stat(path.c_str(), &st) != 0) st.st_size = 0;
	size_t left = st.st_size;
	char head[32];
	bool good = sendAll(fd, head, snprintf(head, sizeof head, "OK %u\n", (unsigned)left));
	while (good && left) {
		const size_t n = fread(chunk, 1, std::min(left, sizeof chunk), f);
		good = n > 0 && sendAll(fd, chunk, n);
		left -= n;
	}
	fclose(f);
	return good;
}

// Written beside it first: a file is never left half written
bool receiveFile(int fd, const std::string &path, size_t size, bool packed) {
	const std::string part = path + ".part";
	FILE *f = fopen(part.c_str(), "wb");
	bool written = f != nullptr;
	if (f) setvbuf(f, nullptr, _IONBF, 0); // the pieces are large already
	z_stream z;
	memset(&z, 0, sizeof z);
	if (packed && inflateInit(&z) != Z_OK) written = false;
	int state = Z_OK;
	size_t filled = 0;
	const auto store = [&] {
		written = written && fwrite(packed ? unpacked : chunk, 1, filled, f) == filled;
		filled = 0;
	};
	for (size_t left = size; left;) {
		char *at = packed ? chunk : chunk + filled;
		const ssize_t n = receive(fd, at, std::min(left, packed ? sizeof chunk : sizeof chunk - filled));
		if (n <= 0) {
			if (f) fclose(f);
			if (packed) inflateEnd(&z);
			remove(part.c_str());
			return false;
		}
		left -= n;
		if (!packed) {
			filled += n;
			if (filled == sizeof chunk || !left) store();
			continue;
		}
		z.next_in = (Bytef *)chunk;
		z.avail_in = n;
		while (written && state == Z_OK && (z.avail_in || z.avail_out == 0)) {
			z.next_out = (Bytef *)unpacked + filled;
			z.avail_out = sizeof unpacked - filled;
			state = inflate(&z, Z_NO_FLUSH);
			filled = sizeof unpacked - z.avail_out;
			if (!z.avail_out || state == Z_STREAM_END) store();
		}
	}
	if (packed) {
		written = written && state == Z_STREAM_END;
		inflateEnd(&z);
	}
	if (f) written = fclose(f) == 0 && written;
	if (!written) return failed(fd, "cannot write it");
	remove(path.c_str());
	return rename(part.c_str(), path.c_str()) == 0 ? ok(fd) : failed(fd, "cannot rename it");
}

bool sendScreen(int fd, bool top) {
	u16 w = 0, h = 0; // as in memory: columns of the screen
	const gfxScreen_t screen = top ? GFX_TOP : GFX_BOTTOM;
	// The next frame is written here while this one is sent: copy it first, right after the screen changes.
	// Otherwise pictures of something that moves show a step that is not on the screen.
	gspWaitForVBlank();
	const u8 *pixels = gfxGetFramebuffer(screen, GFX_LEFT, &w, &h);
	const unsigned bytes = gspGetBytesPerPixel(gfxGetScreenFormat(screen));
	const size_t size = (size_t)w * h * bytes;
	GSPGPU_InvalidateDataCache(pixels, size);
	u8 *copy = (u8 *)malloc(size);
	if (copy) memcpy(copy, pixels, size);
	char head[64], line[32];
	const int n = snprintf(line, sizeof line, "%u %u %u\n", w, h, bytes);
	const int m = snprintf(head, sizeof head, "OK %u\n%s", (unsigned)(size + n), line);
	const bool sent = sendAll(fd, head, m) && sendAll(fd, copy ? copy : pixels, size);
	free(copy);
	return sent;
}

bool say(int fd, const std::string &text) {
	{
		Lock lock;
		message = text;
		hasMessage = true;
		hasReply = false;
	}
	for (u64 end = osGetTime() + REPLY_MS; osGetTime() < end && !stopping; svcSleepThread(2 * 1000 * 1000LL)) {
		std::string text;
		{
			Lock lock;
			if (!hasReply) continue;
			hasReply = false;
			text = reply;
		}
		return ok(fd, text);
	}
	Lock lock;
	hasMessage = false;
	return failed(fd, "no script answered");
}

// The homebrew loader of Luma3DS (Rosalina) starts this file when the app ends, as the Homebrew Launcher asks it to.
Result setNext(const std::string &path) {
	Handle loader;
	Result rc = svcConnectToPort(&loader, "hb:ldr");
	if (R_FAILED(rc)) return rc;
	static char target[256];
	static union {
		u32 count;
		char text[0x400];
	} args;
	memset(&args, 0, sizeof args);
	snprintf(target, sizeof target, "%s", path.c_str() + 5); // without "sdmc:"
	args.count = game.empty() ? 1 : 2;
	const size_t at = sizeof(u32) + snprintf(args.text + sizeof(u32), 256, "%s", path.c_str()) + 1;
	snprintf(args.text + at, 256, "%s", game.c_str());
	u32 *cmd = getThreadCommandBuffer();
	cmd[0] = IPC_MakeHeader(2, 0, 2);
	cmd[1] = IPC_Desc_StaticBuffer(strlen(target) + 1, 0);
	cmd[2] = (u32)target;
	rc = svcSendSyncRequest(loader);
	if (R_SUCCEEDED(rc)) rc = cmd[1];
	if (R_SUCCEEDED(rc)) {
		cmd[0] = IPC_MakeHeader(3, 0, 2);
		cmd[1] = IPC_Desc_StaticBuffer(sizeof args, 1);
		cmd[2] = (u32)&args;
		rc = svcSendSyncRequest(loader);
		if (R_SUCCEEDED(rc)) rc = cmd[1];
	}
	svcCloseHandle(loader);
	return rc;
}

// One request; false ends the connection
bool handle(int fd, const std::string &line) {
	const size_t space = line.find(' ');
	const std::string what = line.substr(0, space), rest = space == std::string::npos ? "" : line.substr(space + 1);
	if (what == "PING") return ok(fd, std::string(MKXPZ_VERSION) + " " + game);
	if (what == "KEYS") {
		unsigned mask = 0, ms = 0;
		if (sscanf(rest.c_str(), "%x %u", &mask, &ms) != 2) return failed(fd, "KEYS MASK MS");
		heldKeys = 0;
		heldUntil = osGetTime() + std::min(ms, 60000u);
		heldKeys = mask;
		return ok(fd);
	}
	if (what == "SHOT") return sendScreen(fd, rest != "bottom");
	if (what == "GET") return allowed(rest, false) ? sendFile(fd, rest) : failed(fd, "not allowed");
	if (what == "PUT" || what == "PUTZ") {
		const size_t last = rest.rfind(' ');
		unsigned size = 0;
		if (last == std::string::npos || sscanf(rest.c_str() + last, "%u", &size) != 1) return failed(fd, "PUT PATH LENGTH");
		const std::string path = rest.substr(0, last);
		if (!allowed(path, true)) {
			failed(fd, "not allowed"); // the bytes that follow are not read
			return false;
		}
		return receiveFile(fd, path, size, what == "PUTZ");
	}
	if (what == "SAY") return say(fd, rest);
	if (what == "RESTART") {
		if (!allowed(rest, false) || rest.size() > 200 || access(rest.c_str(), F_OK) != 0) return failed(fd, "no such app");
		const Result rc = setNext(rest);
		if (R_FAILED(rc)) {
			char text[40];
			snprintf(text, sizeof text, "the loader answers %08lx", (unsigned long)rc);
			return failed(fd, text);
		}
		ok(fd);
		quit = true;
		return false;
	}
	if (what == "QUIT") {
		ok(fd);
		quit = true;
		return false;
	}
	return failed(fd, "unknown request");
}

// What can be on its way at once: with the default of 8 KB and the delay of the Wi-Fi, a new build takes minutes
void largeBuffers(int fd) {
	const int size = 32 * 1024; // more is refused
	if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof size) != 0 || setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof size) != 0)
		fprintf(stderr, "remote: small network buffers (%d)\n", errno);
}

int listenOn(int port) {
	const int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return -1;
	struct sockaddr_in at;
	memset(&at, 0, sizeof at);
	at.sin_family = AF_INET;
	at.sin_port = htons(port);
	at.sin_addr.s_addr = htonl(INADDR_ANY);
	const int on = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
	largeBuffers(fd); // here too: the size is agreed on when a client connects
	if (bind(fd, (struct sockaddr *)&at, sizeof at) == 0 && listen(fd, 1) == 0) return fd;
	close(fd);
	return -1;
}

void run(void *) {
	int server = -1;
	while (!stopping) {
		if (server < 0 && (server = listenOn(PORT)) < 0) {
			svcSleepThread(2000 * 1000 * 1000LL); // no network yet
			continue;
		}
		struct pollfd p = {server, POLLIN, 0};
		const int n = poll(&p, 1, 0);
		if (n < 0 || (p.revents & (POLLERR | POLLNVAL))) { // the network went away, as in sleep mode
			close(server);
			server = -1;
			continue;
		}
		if (n == 0) {
			svcSleepThread(50 * 1000 * 1000LL);
			continue;
		}
		const int fd = accept(server, nullptr, nullptr);
		if (fd < 0) continue;
		largeBuffers(fd);
		fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
		std::string line;
		if (authenticate(fd))
			while (!stopping && readLine(fd, line) && handle(fd, line)) {}
		heldKeys = 0; // a client that is gone holds nothing
		close(fd);
	}
	if (server >= 0) close(server);
}

void copyFile(const std::string &from, const std::string &to) {
	FILE *in = fopen(from.c_str(), "rb"), *out = in ? fopen(to.c_str(), "wb") : nullptr;
	for (size_t n; out && (n = fread(chunk, 1, sizeof chunk, in)) > 0;) fwrite(chunk, 1, n, out);
	if (in) fclose(in);
	if (out) fclose(out);
}
} // namespace

void portalxpRemoteStart(const std::string &gameDir) {
	FILE *f = fopen(KEY_FILE, "rb");
	if (f) {
		char text[129] = {0};
		const size_t n = fread(text, 1, sizeof text - 1, f);
		fclose(f);
		key.assign(text, n);
		while (!key.empty() && (u8)key.back() <= ' ') key.pop_back();
	}
	if (key.size() < 32) {
		fprintf(stderr, "remote: no key in %s: off\n", KEY_FILE);
		return;
	}
	game = gameDir;
	LightLock_Init(&textLock);
	socBuffer = (u32 *)memalign(0x1000, SOC_BYTES);
	const Result rc = socBuffer ? socInit(socBuffer, SOC_BYTES) : -1;
	if (R_FAILED(rc)) {
		fprintf(stderr, "remote: no network (%08lx)\n", (unsigned long)rc);
		free(socBuffer);
		socBuffer = nullptr;
		return;
	}
	aptSetSleepAllowed(false);
	// The Wi-Fi only for this connection: otherwise the console goes away to look for StreetPass
	if (R_SUCCEEDED(ndmuInit())) {
		exclusive = R_SUCCEEDED(NDMU_EnterExclusiveState(NDM_EXCLUSIVE_STATE_INFRASTRUCTURE));
		if (exclusive) NDMU_LockState();
		else ndmuExit();
	}
	if (!exclusive) fprintf(stderr, "remote: the Wi-Fi is shared\n");
	thread = threadCreate(run, nullptr, 32 * 1024, 0x3e, 2, false);
	if (!thread) thread = threadCreate(run, nullptr, 32 * 1024, 0x3e, -2, false); // Old 3DS
	const struct in_addr own = {(in_addr_t)gethostid()};
	printf("\nREMOTE CONTROL FOR TESTS: %s:%d\n", inet_ntoa(own), PORT);
	fprintf(stderr, "remote: %s\n", thread ? "on" : "no thread");
}

void portalxpRemoteStop() {
	stopping = true;
	if (thread) {
		threadJoin(thread, 3000 * 1000 * 1000LL);
		threadFree(thread);
		thread = nullptr;
	}
	if (exclusive) {
		NDMU_UnlockState();
		NDMU_LeaveExclusiveState();
		ndmuExit();
		exclusive = false;
	}
	if (socBuffer) socExit();
	socBuffer = nullptr;
}

unsigned portalxpRemoteKeys() { return heldKeys && osGetTime() < heldUntil ? heldKeys : 0; }
bool portalxpRemoteQuit() { return quit; }

std::string portalxpRemoteSaves(const std::string &saves) {
	const std::string copy = saves + "-remote";
	if (mkdir(copy.c_str(), 0777) != 0) return copy; // there already
	if (DIR *d = opendir(saves.c_str())) {
		while (struct dirent *e = readdir(d)) {
			struct stat st;
			const std::string from = saves + "/" + e->d_name;
			if (stat(from.c_str(), &st) == 0 && S_ISREG(st.st_mode)) copyFile(from, copy + "/" + e->d_name);
		}
		closedir(d);
	}
	return copy;
}

bool portalxpRemoteMessage(std::string &out) {
	if (!hasMessage) return false;
	Lock lock;
	if (!hasMessage) return false;
	hasMessage = false;
	out = message;
	return true;
}

void portalxpRemoteReply(const std::string &text) {
	Lock lock;
	reply = text;
	hasReply = true;
}
