// VIRTUA NBA - RECOMP: updates from the project's GitHub releases (Settings > System).
//
// Checks the latest release of the repository, downloads this system's package (the same zip /
// tar.gz the release workflow publishes) into <program>/update and installs it once the program
// has closed: a small script waits for it, copies the package's files over the program's folder
// (vnba.ini, data/, roms/ and the built game code are not in the package, so they stay) and starts
// the program again. Network work runs in a thread; the menu polls state().
#pragma once
#include <string>

namespace updater {

enum class State { Idle, Checking, UpToDate, Available, Downloading, Ready, Failed };

void setDownloadDir(const std::string& dir);	// <program>/update/ (created by the caller)
void check();			// asks GitHub (in the background)
void download();		// the package of the latest release (in the background)
// starts the script that installs the package when this program exits; the caller then quits
bool install(const std::string& programDir, std::string& error);

State state();
std::string latest();		// tag of the latest release
std::string current();		// this program's release tag, or its build date
int progress();			// download, 0..100
std::string status(bool english);	// one line for the menu

} // namespace updater
