// VIRTUA NBA - RECOMP: online play for two players (the program's "Juego en red").
//
// Lockstep with input delay, over UDP on one port: both machines run the same frames with the
// same inputs. When the guest connects, the host takes a fresh start of the game (reset), sends
// that state (compressed) and both load it, so both start from the same bytes. Each frame runs
// only when both players' inputs for it are known; a player's own input is used `delay` frames
// after it is read, which hides the network's latency. Every packet repeats the recent inputs
// (lost packets need no resend). Every two seconds both compare a hash of the main RAM.
// The emulation must be deterministic: no threaded rendering while a session lasts.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace netplay {

constexpr int kDefaultPort = 19713;

enum class Phase { Off, Waiting, Connecting, Transfer, Running, Ended };

struct Callbacks {
	// host: start the game afresh and serialize it
	std::function<bool(std::vector<uint8_t>& state)> takeState;
	// both: load the session's starting state (the host loads its own too)
	std::function<bool(const std::vector<uint8_t>& state)> loadState;
};

// what both must have in common: game code, region, widescreen (it patches the game's memory)
struct Match {
	uint32_t gameKey = 0;
	uint8_t region = 0;
	uint8_t widescreen = 0;
};

void setCallbacks(const Callbacks& cb);
bool host(int port, int delay, const Match& m, std::string& error);
bool join(const std::string& address, int port, const Match& m, std::string& error);
void stop();	// leave (the other side is told)
void update();	// every iteration of the main loop: network, handshake, transfer

Phase phase();
bool active();		// connecting, transferring or running
bool running();
bool isHost();
int delay();
std::string status(bool english);	// for the menu
std::string localAddresses();		// this computer's IPv4 addresses (for the host to share)

// lockstep, while running
void setLocalInput(uint16_t bits);	// once per frame: this player's input (used `delay` frames later)
bool frameReady();			// both inputs of the current frame are known
uint16_t input(int player);		// player 0 = host, 1 = guest, for the current frame
bool wantsHash();			// the current frame's RAM hash is compared
void frameDone(uint64_t ramHash);	// after running the frame (hash: only when wantsHash())
uint32_t frame();
int pingMs();

} // namespace netplay
