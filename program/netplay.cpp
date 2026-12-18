// VIRTUA NBA - RECOMP: online play (see netplay.h).
#include "netplay.h"
#include <zlib.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <map>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
typedef int socklen_t;
#define CLOSESOCK closesocket
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int SOCKET;
#define INVALID_SOCKET (-1)
#define CLOSESOCK close
#endif

namespace netplay {
namespace {

constexpr uint32_t kMagic = 0x41424E56;	// "VNBA"
constexpr uint16_t kProtocol = 1;
constexpr int kChunk = 1100;		// bytes of state per packet
constexpr int kWindow = 48;		// chunks sent per request
constexpr int kMaxInputs = 32;		// inputs repeated per packet
constexpr int kRing = 1024;		// frames of inputs kept
constexpr int kHashEvery = 120;
constexpr double kTimeout = 10.0;	// seconds without packets: the connection is lost

enum : uint8_t { HELLO = 1, WELCOME, REJECT, CHUNK, NEED, READY, START, INPUT, BYE };
enum : uint8_t { R_PROTOCOL = 1, R_GAME, R_REGION, R_WIDESCREEN, R_BUSY };

Callbacks cbs;
SOCKET sock = INVALID_SOCKET;
sockaddr_in peer {};
bool havePeer;
bool hosting;
Phase ph = Phase::Off;
Match match;
int inputDelay = 2;
std::string err;		// why the session ended / failed
bool desync;
double lastRecv, lastSend, started;

// state transfer
std::vector<uint8_t> raw, comp;
uint32_t rawSize, compSize, chunks;
std::vector<bool> got;
uint32_t firstMissing;
double lastNeed, lastHello, lastReady, lastStart;
bool startAcked;

// lockstep
uint32_t cur;				// frame to run next
std::array<uint16_t, kRing> localIn, remoteIn;
uint32_t localNext;			// next local frame to record (cur + delay after the first)
uint32_t remoteNext;			// first remote frame not yet received
uint32_t remoteAcked;			// the other side has our inputs up to here (exclusive)
bool localSet;
std::map<uint32_t, uint64_t> myHash, theirHash;
int ping = -1;
double pingSentAt;
uint32_t pingSeq, theirSeq;	// ours (echoed back by the other side) and the last one of theirs

double now()
{
	using namespace std::chrono;
	return duration<double>(steady_clock::now().time_since_epoch()).count();
}

bool sockInit()
{
#ifdef _WIN32
	static bool done;
	if (!done) {
		WSADATA w;
		if (WSAStartup(MAKEWORD(2, 2), &w) != 0)
			return false;
		done = true;
	}
#endif
	return true;
}

bool openSocket(int port, std::string& e)
{
	if (!sockInit()) { e = "Winsock"; return false; }
	sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (sock == INVALID_SOCKET) { e = "socket"; return false; }
	sockaddr_in a {};
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_ANY);
	a.sin_port = htons((uint16_t)port);
	if (bind(sock, (sockaddr *)&a, sizeof(a)) != 0) {
		e = "port " + std::to_string(port);
		CLOSESOCK(sock);
		sock = INVALID_SOCKET;
		return false;
	}
#ifdef _WIN32
	u_long nb = 1;
	ioctlsocket(sock, FIONBIO, &nb);
#else
	fcntl(sock, F_SETFL, fcntl(sock, F_GETFL) | O_NONBLOCK);
#endif
	return true;
}

void closeSocket()
{
	if (sock != INVALID_SOCKET)
		CLOSESOCK(sock);
	sock = INVALID_SOCKET;
}

// packets: magic, type, payload (little endian)
struct Out {
	uint8_t b[1400];
	int n = 0;
	explicit Out(uint8_t type) { u32(kMagic); u8(type); }
	void u8(uint8_t v) { b[n++] = v; }
	void u16(uint16_t v) { memcpy(b + n, &v, 2); n += 2; }
	void u32(uint32_t v) { memcpy(b + n, &v, 4); n += 4; }
	void u64(uint64_t v) { memcpy(b + n, &v, 8); n += 8; }
	void bytes(const void *p, int len) { memcpy(b + n, p, len); n += len; }
};
struct In {
	const uint8_t *b;
	int n, at = 5;
	bool ok = true;
	template<typename T> T get() { T v {}; if (at + (int)sizeof(T) > n) { ok = false; return v; } memcpy(&v, b + at, sizeof(T)); at += sizeof(T); return v; }
};

// tests: VNBA_NET_LOSS=<percent> drops packets, VNBA_NET_LAG=<ms> delays them (one way)
struct Delayed { double at; std::vector<uint8_t> data; };
std::vector<Delayed> delayed;
const int testLoss = getenv("VNBA_NET_LOSS") ? atoi(getenv("VNBA_NET_LOSS")) : 0;
const int testLag = getenv("VNBA_NET_LAG") ? atoi(getenv("VNBA_NET_LAG")) : 0;

void rawSend(const uint8_t *b, int n)
{
	sendto(sock, (const char *)b, n, 0, (const sockaddr *)&peer, sizeof(peer));
}

void send(const Out& o)
{
	if (sock == INVALID_SOCKET || !havePeer)
		return;
	lastSend = now();
	if (testLoss > 0 && rand() % 100 < testLoss)
		return;
	if (testLag > 0) {
		delayed.push_back({ lastSend + testLag / 1000.0, std::vector<uint8_t>(o.b, o.b + o.n) });
		return;
	}
	rawSend(o.b, o.n);
}

void flushDelayed()
{
	const double t = now();
	size_t k = 0;
	for (size_t i = 0; i < delayed.size(); i++) {
		if (delayed[i].at <= t) rawSend(delayed[i].data.data(), (int)delayed[i].data.size());
		else {
			if (k != i) delayed[k] = std::move(delayed[i]);
			k++;
		}
	}
	delayed.resize(k);
}

void end(const std::string& why)
{
	if (ph == Phase::Off || ph == Phase::Ended)
		return;
	err = why;
	ph = Phase::Ended;
	fprintf(stderr, "netplay: ended (%s) at frame %u\n", why.c_str(), cur);
	closeSocket();
}

void sendInputs()
{
	Out o(INPUT);
	o.u32(remoteNext);		// we have their inputs up to here
	const uint32_t first = std::max(remoteAcked, localNext > kMaxInputs ? localNext - kMaxInputs : 0);
	const uint32_t n = localNext > first ? localNext - first : 0;
	o.u32(first);
	o.u8((uint8_t)n);
	for (uint32_t f = first; f < first + n; f++)
		o.u16(localIn[f % kRing]);
	// the latest RAM hash we have
	if (!myHash.empty()) { o.u32(myHash.rbegin()->first); o.u64(myHash.rbegin()->second); }
	else { o.u32(0xFFFFFFFF); o.u64(0); }
	o.u32(pingSeq);
	o.u32(theirSeq);
	send(o);
}

void compareHashes()
{
	for (auto it = theirHash.begin(); it != theirHash.end();) {
		auto m = myHash.find(it->first);
		if (m != myHash.end()) {
			if (m->second != it->second)
				desync = true;
			fprintf(stderr, "netplay: frame %u hash %016llx/%016llx %s\n", it->first, (unsigned long long)m->second,
					(unsigned long long)it->second, m->second == it->second ? "ok" : "DIFFERENT");
			it = theirHash.erase(it);
		}
		else
			++it;
	}
	while (myHash.size() > 8) myHash.erase(myHash.begin());
	while (theirHash.size() > 8) theirHash.erase(theirHash.begin());
}

void beginRunning()
{
	ph = Phase::Running;
	cur = 0;
	localIn.fill(0);
	remoteIn.fill(0);
	// the first `delay` frames of both players are empty
	localNext = (uint32_t)inputDelay;
	remoteNext = (uint32_t)inputDelay;
	remoteAcked = 0;
	localSet = false;
	myHash.clear();
	theirHash.clear();
	desync = false;
	started = now();
	fprintf(stderr, "netplay: running as %s, delay %d\n", hosting ? "host" : "guest", inputDelay);
}

void onPacket(const uint8_t *data, int len, const sockaddr_in& from)
{
	if (len < 5) return;
	uint32_t magic;
	memcpy(&magic, data, 4);
	if (magic != kMagic) return;
	In in { data, len };
	const uint8_t type = data[4];
	const bool fromPeer = havePeer && from.sin_addr.s_addr == peer.sin_addr.s_addr && from.sin_port == peer.sin_port;

	if (hosting && type == HELLO) {
		const uint16_t proto = in.get<uint16_t>();
		Match m;
		m.gameKey = in.get<uint32_t>();
		m.region = in.get<uint8_t>();
		m.widescreen = in.get<uint8_t>();
		const sockaddr_in save = peer;
		const bool saveHave = havePeer;
		peer = from;
		havePeer = true;
		uint8_t reason = 0;
		if (saveHave && !fromPeer) reason = R_BUSY;
		else if (proto != kProtocol) reason = R_PROTOCOL;
		else if (m.gameKey != match.gameKey) reason = R_GAME;
		else if (m.region != match.region) reason = R_REGION;
		else if (m.widescreen != match.widescreen) reason = R_WIDESCREEN;
		if (reason) {
			Out o(REJECT);
			o.u8(reason);
			send(o);
			peer = save;
			havePeer = saveHave;
			return;
		}
		lastRecv = now();
		if (ph == Phase::Waiting) {
			// the session's start: a fresh game, compressed
			raw.clear();
			if (!cbs.takeState || !cbs.takeState(raw) || raw.empty()) { end("state"); return; }
			uLongf cl = compressBound((uLong)raw.size());
			comp.resize(cl);
			if (compress2(comp.data(), &cl, raw.data(), (uLong)raw.size(), 6) != Z_OK) { end("zlib"); return; }
			comp.resize(cl);
			rawSize = (uint32_t)raw.size();
			compSize = (uint32_t)comp.size();
			chunks = (compSize + kChunk - 1) / kChunk;
			fprintf(stderr, "netplay: start state %u bytes, %u compressed, %u packets\n", rawSize, compSize, chunks);
			ph = Phase::Transfer;
			startAcked = false;
		}
		Out o(WELCOME);
		o.u8((uint8_t)inputDelay);
		o.u32(rawSize);
		o.u32(compSize);
		o.u32(chunks);
		send(o);
		return;
	}
	if (!fromPeer) return;
	lastRecv = now();

	switch (type) {
	case WELCOME:
		if (!hosting && ph == Phase::Connecting) {
			inputDelay = in.get<uint8_t>();
			rawSize = in.get<uint32_t>();
			compSize = in.get<uint32_t>();
			chunks = in.get<uint32_t>();
			if (!in.ok || chunks == 0 || compSize > 512u << 20) { end("welcome"); return; }
			comp.assign(compSize, 0);
			got.assign(chunks, false);
			firstMissing = 0;
			ph = Phase::Transfer;
		}
		break;
	case REJECT:
		if (!hosting) {
			static const char *why[] = { "", "protocol", "game", "region", "widescreen", "busy" };
			const uint8_t r = in.get<uint8_t>();
			end(std::string("reject:") + (r < 6 ? why[r] : "?"));
		}
		break;
	case NEED:
		if (hosting && ph == Phase::Transfer) {
			const uint32_t from = in.get<uint32_t>();
			for (uint32_t i = from; i < std::min(chunks, from + kWindow); i++) {
				Out o(CHUNK);
				o.u32(i);
				const int n = (int)std::min<uint32_t>(kChunk, compSize - i * kChunk);
				o.u16((uint16_t)n);
				o.bytes(comp.data() + (size_t)i * kChunk, n);
				send(o);
			}
		}
		break;
	case CHUNK:
		if (!hosting && ph == Phase::Transfer) {
			const uint32_t i = in.get<uint32_t>();
			const uint16_t n = in.get<uint16_t>();
			if (!in.ok || i >= chunks || in.at + n > len || (size_t)i * kChunk + n > comp.size()) return;
			if (!got[i]) {
				memcpy(comp.data() + (size_t)i * kChunk, data + in.at, n);
				got[i] = true;
			}
			while (firstMissing < chunks && got[firstMissing]) firstMissing++;
			if (firstMissing == chunks && raw.size() != rawSize) {
				raw.assign(rawSize, 0);
				uLongf rl = rawSize;
				if (uncompress(raw.data(), &rl, comp.data(), compSize) != Z_OK || rl != rawSize) { end("zlib"); return; }
				if (!cbs.loadState || !cbs.loadState(raw)) { end("state"); return; }
				lastReady = 0;
			}
		}
		break;
	case READY:
		if (hosting && ph == Phase::Transfer) {
			// the guest has loaded the start: load it here too, so both begin from the same bytes
			if (!cbs.loadState || !cbs.loadState(raw)) { end("state"); return; }
			beginRunning();
			lastStart = 0;
		}
		if (hosting && ph == Phase::Running && !startAcked) {
			Out o(START);
			send(o);
		}
		break;
	case START:
		if (!hosting && ph == Phase::Transfer && raw.size() == rawSize && firstMissing == chunks)
			beginRunning();
		break;
	case INPUT:
		if (ph == Phase::Running) {
			if (hosting) startAcked = true;
			const uint32_t ack = in.get<uint32_t>();
			const uint32_t first = in.get<uint32_t>();
			const uint8_t n = in.get<uint8_t>();
			for (uint32_t f = first; f < first + n; f++) {
				const uint16_t bits = in.get<uint16_t>();
				if (!in.ok) return;
				if (f == remoteNext && f < cur + kRing) {	// in order (packets repeat the recent ones)
					remoteIn[f % kRing] = bits;
					remoteNext++;
				}
			}
			const uint32_t hf = in.get<uint32_t>();
			const uint64_t h = in.get<uint64_t>();
			const uint32_t seq = in.get<uint32_t>(), echo = in.get<uint32_t>();
			static uint32_t lastHf = 0xFFFFFFFF;
			if (in.ok && hf != 0xFFFFFFFF && hf != lastHf) { theirHash[hf] = h; lastHf = hf; }
			if (in.ok) theirSeq = seq;
			if (in.ok && echo == pingSeq && pingSentAt > 0) {	// round trip
				ping = (int)((now() - pingSentAt) * 1000);
				pingSentAt = 0;
			}
			if (ack > remoteAcked) remoteAcked = std::min(ack, localNext);
			compareHashes();
		}
		break;
	case BYE:
		end("bye");
		break;
	}
}

} // namespace

void setCallbacks(const Callbacks& cb) { cbs = cb; }

static void reset()
{
	closeSocket();
	havePeer = false;
	raw.clear(); comp.clear(); got.clear();
	err.clear();
	desync = false;
	ping = -1;
	pingSeq = theirSeq = 0;
	pingSentAt = 0;
	lastRecv = lastSend = now();
}

bool host(int port, int delay, const Match& m, std::string& error)
{
	stop();
	reset();
	if (!openSocket(port, error)) return false;
	hosting = true;
	match = m;
	inputDelay = std::clamp(delay, 1, 10);
	ph = Phase::Waiting;
	return true;
}

bool join(const std::string& address, int port, const Match& m, std::string& error)
{
	stop();
	reset();
	if (!sockInit()) { error = "Winsock"; return false; }
	addrinfo hints {}, *res = nullptr;
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_DGRAM;
	if (getaddrinfo(address.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || res == nullptr) {
		error = "address";
		return false;
	}
	memcpy(&peer, res->ai_addr, sizeof(peer));
	freeaddrinfo(res);
	if (!openSocket(0, error)) return false;
	havePeer = true;
	hosting = false;
	match = m;
	ph = Phase::Connecting;
	lastHello = 0;
	started = now();
	return true;
}

void stop()
{
	if (sock != INVALID_SOCKET && havePeer) {
		Out o(BYE);
		for (int i = 0; i < 3; i++) send(o);
	}
	closeSocket();
	ph = Phase::Off;
	havePeer = false;
}

void update()
{
	if (sock == INVALID_SOCKET) return;
	if (!delayed.empty()) flushDelayed();
	uint8_t buf[1500];
	for (int i = 0; i < 256; i++) {
		sockaddr_in from {};
		socklen_t fl = sizeof(from);
		const int n = (int)recvfrom(sock, (char *)buf, sizeof(buf), 0, (sockaddr *)&from, &fl);
		if (n <= 0) break;
		onPacket(buf, n, from);
		if (sock == INVALID_SOCKET) return;
	}
	const double t = now();
	switch (ph) {
	case Phase::Connecting:
		if (t - lastHello > 0.25) {
			Out o(HELLO);
			o.u16(kProtocol);
			o.u32(match.gameKey);
			o.u8(match.region);
			o.u8(match.widescreen);
			send(o);
			lastHello = t;
		}
		if (t - started > kTimeout) end("timeout-connect");
		break;
	case Phase::Transfer:
		if (!hosting) {
			if (firstMissing < chunks && t - lastNeed > 0.025) {
				Out o(NEED);
				o.u32(firstMissing);
				send(o);
				lastNeed = t;
			}
			if (firstMissing == chunks && raw.size() == rawSize && t - lastReady > 0.1) {
				Out o(READY);
				send(o);
				lastReady = t;
			}
		}
		if (t - lastRecv > kTimeout) end("timeout");
		break;
	case Phase::Running:
		if (hosting && !startAcked && t - lastStart > 0.1) {
			Out o(START);
			send(o);
			lastStart = t;
		}
		if (t - lastSend > 0.016) sendInputs();	// also while waiting for the other side
		if (pingSentAt == 0 && t - started > 1) {	// a ping every second, carried by the inputs
			static double lastPing;
			if (t - lastPing > 1) { pingSeq++; pingSentAt = t; lastPing = t; }
		}
		if (t - lastRecv > kTimeout) end("timeout");
		if (desync) end("desync");
		break;
	default:
		break;
	}
}

Phase phase() { return ph; }
bool active() { return ph == Phase::Connecting || ph == Phase::Transfer || ph == Phase::Running || (ph == Phase::Waiting); }
bool running() { return ph == Phase::Running; }
bool isHost() { return hosting; }
int delay() { return inputDelay; }
uint32_t frame() { return cur; }
int pingMs() { return ping; }

void setLocalInput(uint16_t bits)
{
	if (ph != Phase::Running || localSet) return;
	if (localNext >= cur + kRing - 1) return;	// far ahead of the other side: wait
	localIn[localNext % kRing] = bits;
	localNext++;
	localSet = true;
	sendInputs();
}

bool frameReady() { return ph == Phase::Running && localNext > cur && remoteNext > cur; }

uint16_t input(int player)
{
	const uint16_t mine = localIn[cur % kRing], theirs = remoteIn[cur % kRing];
	return (player == 0) == hosting ? mine : theirs;
}

bool wantsHash() { return cur % kHashEvery == kHashEvery - 1; }

void frameDone(uint64_t ramHash)
{
	if (wantsHash()) {
		myHash[cur] = ramHash;
		compareHashes();
	}
	cur++;
	localSet = false;
}

std::string status(bool en)
{
	auto T = [en](const char *es, const char *e) { return std::string(en ? e : es); };
	switch (ph) {
	case Phase::Off: return T("Sin conexión", "Not connected");
	case Phase::Waiting: return T("Esperando a otro jugador…", "Waiting for another player…");
	case Phase::Connecting: return T("Conectando…", "Connecting…");
	case Phase::Transfer: {
		if (hosting) return T("Enviando la partida…", "Sending the game…");
		const int pc = chunks ? (int)(100.0 * firstMissing / chunks) : 0;
		return T("Recibiendo la partida ", "Receiving the game ") + std::to_string(pc) + " %";
	}
	case Phase::Running: {
		std::string s = T("Conectado", "Connected");
		if (ping >= 0) s += " · " + std::to_string(ping) + " ms";
		s += T(" · retardo ", " · delay ") + std::to_string(inputDelay);
		return s;
	}
	case Phase::Ended:
		if (err == "bye") return T("El otro jugador salió", "The other player left");
		if (err == "desync") return T("Las partidas se desincronizaron", "The games went out of sync");
		if (err == "timeout") return T("Se perdió la conexión", "The connection was lost");
		if (err == "timeout-connect") return T("No hubo respuesta del anfitrión", "No answer from the host");
		if (err == "reject:game") return T("El otro jugador tiene otra versión del juego", "The other player has another version of the game");
		if (err == "reject:region") return T("La región del juego no coincide", "The game's region does not match");
		if (err == "reject:widescreen") return T("La opción Panorámico no coincide", "The Widescreen setting does not match");
		if (err == "reject:busy") return T("El anfitrión ya tiene otro jugador", "The host already has another player");
		if (err == "reject:protocol") return T("Versión del programa distinta", "Different program version");
		return T("Error de red: ", "Network error: ") + err;
	}
	return "";
}

std::string localAddresses()
{
	std::string out;
#ifdef _WIN32
	sockInit();
	ULONG size = 16384;
	std::vector<uint8_t> buf(size);
	auto *a = (IP_ADAPTER_ADDRESSES *)buf.data();
	if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, a, &size) == NO_ERROR)
		for (; a; a = a->Next) {
			if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
			for (auto *u = a->FirstUnicastAddress; u; u = u->Next) {
				char s[64];
				inet_ntop(AF_INET, &((sockaddr_in *)u->Address.lpSockaddr)->sin_addr, s, sizeof(s));
				out += (out.empty() ? "" : ", ") + std::string(s);
			}
		}
#else
	ifaddrs *ifa = nullptr;
	if (getifaddrs(&ifa) == 0) {
		for (ifaddrs *i = ifa; i; i = i->ifa_next) {
			if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
			char s[64];
			inet_ntop(AF_INET, &((sockaddr_in *)i->ifa_addr)->sin_addr, s, sizeof(s));
			if (strncmp(s, "127.", 4) == 0) continue;
			out += (out.empty() ? "" : ", ") + std::string(s);
		}
		freeifaddrs(ifa);
	}
#endif
	return out;
}

} // namespace netplay
