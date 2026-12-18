// VIRTUA NBA - RECOMP: updates from GitHub releases (see updater.h).
#include "updater.h"
#include "vnba/game/vnba_game.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#else
#include <unistd.h>
#endif

#ifndef VNBA_RELEASE_TAG
#define VNBA_RELEASE_TAG ""
#endif

namespace updater {
namespace {

// the game's releases (its profile): https://api.github.com/repos/<owner/name>/releases/latest
std::string apiUrl() { return std::string("https://api.github.com/repos/") + vnba::game::profile().githubRepo + "/releases/latest"; }
#ifdef _WIN32
#define kAsset (vnba::game::profile().assetWin)
#else
#define kAsset (vnba::game::profile().assetLinux)
#endif
const char *kAgent = "NAOMI-Recomp-updater";

std::mutex mtx;
std::atomic<State> st { State::Idle };
std::atomic<long long> got { 0 };
std::string tag, published, url, err, file;
long long size;
std::thread worker;
// quitting while a check or a download runs: let the process end without waiting for it
// (a joinable std::thread destroyed at exit would abort the program)
struct DetachAtExit { ~DetachAtExit() { if (worker.joinable()) worker.detach(); } } detachAtExit;

void fail(const std::string& e)
{
	std::lock_guard<std::mutex> _(mtx);
	err = e;
	st = State::Failed;
}

// "Dec 18 2026" -> "2026-12-18"
std::string buildDate()
{
	if (const char *fake = getenv("VNBA_FAKE_BUILD_DATE"))	// tests: pretend to be an older program
		return fake;
	static const char *m[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
	const char *d = __DATE__;
	int mo = 1;
	for (int i = 0; i < 12; i++) if (!strncmp(d, m[i], 3)) mo = i + 1;
	char b[16];
	snprintf(b, sizeof(b), "%.4s-%02d-%02d", d + 7, mo, atoi(d + 4));
	return b;
}

// the value of "key": in GitHub's JSON, starting at `from` (strings only, no escapes needed here)
std::string jsonString(const std::string& j, const char *key, size_t from = 0, size_t *at = nullptr)
{
	const std::string k = std::string("\"") + key + "\"";
	size_t p = j.find(k, from);
	if (p == std::string::npos) return "";
	p = j.find(':', p + k.size());
	if (p == std::string::npos) return "";
	p = j.find_first_not_of(" \t\r\n", p + 1);
	if (p == std::string::npos) return "";
	if (at) *at = p;
	if (j[p] != '"') {	// a number
		size_t e = j.find_first_of(",}\r\n", p);
		return j.substr(p, e - p);
	}
	size_t e = j.find('"', p + 1);
	return e == std::string::npos ? "" : j.substr(p + 1, e - p - 1);
}

#ifdef _WIN32
std::wstring wide(const std::string& s)
{
	std::wstring w(MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0), 0);
	MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], (int)w.size());
	if (!w.empty()) w.pop_back();
	return w;
}

// GET url (redirects followed); body into `out` or into the file `path`
bool httpGet(const std::string& u, std::string *out, const std::string& path, std::string& e)
{
	const std::wstring wu = wide(u);
	URL_COMPONENTS c {};
	c.dwStructSize = sizeof(c);
	wchar_t host[256], urlPath[2048];
	c.lpszHostName = host; c.dwHostNameLength = 256;
	c.lpszUrlPath = urlPath; c.dwUrlPathLength = 2048;
	if (!WinHttpCrackUrl(wu.c_str(), 0, 0, &c)) { e = "url"; return false; }
	HINTERNET s = WinHttpOpen(L"NAOMI-Recomp-updater", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (!s) s = WinHttpOpen(L"NAOMI-Recomp-updater", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (!s) { e = "WinHttpOpen"; return false; }
	HINTERNET cn = WinHttpConnect(s, host, c.nPort, 0);
	HINTERNET rq = cn ? WinHttpOpenRequest(cn, L"GET", urlPath, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
			c.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : nullptr;
	bool ok = false;
	FILE *f = nullptr;
	if (rq && WinHttpSendRequest(rq, L"Accept: application/vnd.github+json\r\n", (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)
			&& WinHttpReceiveResponse(rq, nullptr)) {
		DWORD code = 0, len = sizeof(code);
		WinHttpQueryHeaders(rq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &len, WINHTTP_NO_HEADER_INDEX);
		if (code != 200) e = "HTTP " + std::to_string(code);
		else {
			if (!path.empty()) f = _wfopen(wide(path).c_str(), L"wb");
			if (!path.empty() && !f) e = "file";
			else {
				ok = true;
				std::vector<char> buf(65536);
				for (;;) {
					DWORD n = 0;
					if (!WinHttpReadData(rq, buf.data(), (DWORD)buf.size(), &n)) { ok = false; e = "read"; break; }
					if (n == 0) break;
					if (f) { if (fwrite(buf.data(), 1, n, f) != n) { ok = false; e = "write"; break; } }
					else out->append(buf.data(), n);
					got += n;
				}
			}
		}
	}
	else if (e.empty())
		e = "connection " + std::to_string(GetLastError());
	if (f) fclose(f);
	if (rq) WinHttpCloseHandle(rq);
	if (cn) WinHttpCloseHandle(cn);
	WinHttpCloseHandle(s);
	return ok;
}
#else
std::string shq(const std::string& s)	// single-quoted for the shell
{
	std::string r = "'";
	for (char c : s) { if (c == '\'') r += "'\\''"; else r += c; }
	return r + "'";
}

std::string exeName()	// this program's file name (to start it again)
{
	char b[4096];
	const ssize_t n = readlink("/proc/self/exe", b, sizeof(b) - 1);
	if (n <= 0) return vnba::game::profile().exeName;
	std::string p(b, n);
	return p.substr(p.find_last_of('/') + 1);
}
bool httpGet(const std::string& u, std::string *out, const std::string& path, std::string& e)
{
	std::string cmd;
	const std::string out1 = path.empty() ? "-" : path;
	if (system("command -v curl >/dev/null 2>&1") == 0)
		cmd = "curl -fsSL --retry 2 -A " + shq(kAgent) + " -H 'Accept: application/vnd.github+json' -o " + shq(out1) + " " + shq(u);
	else if (system("command -v wget >/dev/null 2>&1") == 0)
		cmd = "wget -q -U " + shq(kAgent) + " -O " + shq(out1) + " " + shq(u);
	else { e = "curl/wget"; return false; }
	if (!path.empty()) {
		// the download's progress is read from the file's size
		const int r = system((cmd + " 2>/dev/null").c_str());
		if (r != 0) { e = "download"; return false; }
		return true;
	}
	FILE *p = popen((cmd + " 2>/dev/null").c_str(), "r");
	if (!p) { e = "popen"; return false; }
	char buf[65536];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), p)) > 0) out->append(buf, n);
	if (pclose(p) != 0) { e = "HTTP"; return false; }
	return true;
}
#endif

long long fileBytes(const std::string& p)
{
	struct stat s;
	return stat(p.c_str(), &s) == 0 ? (long long)s.st_size : 0;
}

void join() { if (worker.joinable()) worker.join(); }

} // namespace

std::string current()
{
	return VNBA_RELEASE_TAG[0] ? VNBA_RELEASE_TAG : buildDate();
}

void check()
{
	const State s = st;
	if (s == State::Checking || s == State::Downloading) return;
	join();
	st = State::Checking;
	worker = std::thread([] {
		std::string j, e;
		if (!httpGet(apiUrl(), &j, "", e)) { fail(e); return; }
		const std::string t = jsonString(j, "tag_name"), pub = jsonString(j, "published_at");
		size_t at = j.find(std::string("\"") + kAsset + "\"");
		if (t.empty() || pub.size() < 10) { fail("json"); return; }
		std::string u;
		long long sz = 0;
		if (at != std::string::npos) {
			u = jsonString(j, "browser_download_url", at);
			sz = atoll(jsonString(j, "size", at).c_str());
		}
		// newer: another tag, published on or after this program's build (local builds: after)
		const std::string day = pub.substr(0, 10), built = buildDate();
		const bool newer = t != VNBA_RELEASE_TAG && (VNBA_RELEASE_TAG[0] ? day >= built : day > built);
		std::lock_guard<std::mutex> _(mtx);
		tag = t; published = day; url = u; size = sz;
		if (newer && u.empty()) { err = "asset"; st = State::Failed; return; }
		st = newer ? State::Available : State::UpToDate;
	});
}

void download()
{
	if (st != State::Available) return;
	join();
	got = 0;
	st = State::Downloading;
	worker = std::thread([] {
		std::string u, path;
		{
			std::lock_guard<std::mutex> _(mtx);
			u = url;
			path = file;
		}
		std::string e;
		const bool ok = httpGet(u, nullptr, path, e);
		if (!ok || (size > 0 && fileBytes(path) != size)) { remove(path.c_str()); fail(e.empty() ? "size" : e); return; }
		st = State::Ready;
	});
}

bool install(const std::string& dir, std::string& e)
{
	if (st != State::Ready) { e = "not ready"; return false; }
	std::string pkg;
	{
		std::lock_guard<std::mutex> _(mtx);
		pkg = file;
	}
#ifdef _WIN32
	// PowerShell: wait for this program, unpack, copy over the folder (robocopy merges), start it again
	const std::string script = dir + "update\\vnba_update.ps1";
	FILE *f = _wfopen(wide(script).c_str(), L"wb");
	if (!f) { e = "script"; return false; }
	fputs("\xEF\xBB\xBF"
		"param([int]$ProcId, [string]$Package, [string]$Dest, [string]$Exe)\r\n"
		"$log = Join-Path $Dest 'update.log'\r\n"
		"try {\r\n"
		"  Wait-Process -Id $ProcId -Timeout 60 -ErrorAction SilentlyContinue\r\n"
		"  Start-Sleep -Milliseconds 500\r\n"
		"  $tmp = Join-Path $env:TEMP ('vnba_update_' + [guid]::NewGuid().ToString('N'))\r\n"
		"  Expand-Archive -LiteralPath $Package -DestinationPath $tmp -Force\r\n"
		"  $src = (Get-ChildItem -LiteralPath $tmp -Directory | Select-Object -First 1).FullName\r\n"
		"  & robocopy $src $Dest /E /R:3 /W:1 /XF vnba.ini /NFL /NDL /NJH /NJS /NP | Out-Null\r\n"
		"  if ($LASTEXITCODE -ge 8) { throw \"robocopy $LASTEXITCODE\" }\r\n"
		"  Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue\r\n"
		"  Remove-Item -LiteralPath $Package -Force -ErrorAction SilentlyContinue\r\n"
		"  Set-Content -LiteralPath $log -Value ('Updated ' + (Get-Date))\r\n"
		"} catch {\r\n"
		"  Set-Content -LiteralPath $log -Value ('Update failed: ' + $_)\r\n"
		"}\r\n"
		"Start-Process -FilePath (Join-Path $Dest $Exe) -WorkingDirectory $Dest\r\n", f);
	fclose(f);
	wchar_t exePath[MAX_PATH];
	GetModuleFileNameW(nullptr, exePath, MAX_PATH);
	std::wstring exeName = exePath;
	exeName = exeName.substr(exeName.find_last_of(L"\\/") + 1);
	std::wstring d = wide(dir);
	if (!d.empty() && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();
	std::wstring cmd = L"powershell.exe -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" + wide(script)
			+ L"\" -ProcId " + std::to_wstring(GetCurrentProcessId()) + L" -Package \"" + wide(pkg) + L"\" -Dest \"" + d
			+ L"\" -Exe \"" + exeName + L"\"";
	STARTUPINFOW si {};
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi {};
	if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
		e = "powershell " + std::to_string(GetLastError());
		return false;
	}
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return true;
#else
	const std::string script = dir + "update/vnba_update.sh";
	FILE *f = fopen(script.c_str(), "w");
	if (!f) { e = "script"; return false; }
	fprintf(f, "#!/bin/sh\n"
		"# waits for the program, unpacks the new version over its folder and starts it again\n"
		"while kill -0 %d 2>/dev/null; do sleep 0.3; done\n"
		"tmp=$(mktemp -d) || exit 1\n"
		"if tar -xzf %s -C \"$tmp\" && src=$(find \"$tmp\" -mindepth 1 -maxdepth 1 -type d | head -n 1) && [ -n \"$src\" ] &&\n"
		"   rm -f \"$src/vnba.ini\" && cp -rf \"$src/.\" %s; then echo \"Updated $(date)\" > %s/update.log;\n"
		"else echo \"Update failed $(date)\" > %s/update.log; fi\n"
		"rm -rf \"$tmp\" %s\n"
		"cd %s && exec ./%s 2>vnba.log\n",
		(int)getpid(), shq(pkg).c_str(), shq(dir).c_str(), shq(dir).c_str(), shq(dir).c_str(), shq(pkg).c_str(), shq(dir).c_str(),
		shq(exeName()).c_str());
	fclose(f);
	chmod(script.c_str(), 0755);
	if (system(("setsid " + shq(script) + " >/dev/null 2>&1 &").c_str()) != 0) { e = "script"; return false; }
	return true;
#endif
}

// where the download goes (set before download(); kept here so the thread needs no arguments)
void setDownloadDir(const std::string& dir)
{
	std::lock_guard<std::mutex> _(mtx);
	file = dir + kAsset;
}

State state() { return st; }
std::string latest() { std::lock_guard<std::mutex> _(mtx); return tag; }
int progress()
{
	std::string p;
	long long total;
	{
		std::lock_guard<std::mutex> _(mtx);
		p = file;
		total = size;
	}
	if (total <= 0) return 0;
#ifdef _WIN32
	const long long have = got;
#else
	const long long have = fileBytes(p);
#endif
	return (int)std::min<long long>(100, have * 100 / total);
}

std::string status(bool en)
{
	auto T = [en](const char *es, const char *e) { return std::string(en ? e : es); };
	switch ((State)st) {
	case State::Idle: return T("Buscar", "Check");
	case State::Checking: return T("Buscando…", "Checking…");
	case State::UpToDate: return T("Tienes la última", "Up to date");
	case State::Available: return T("Nueva: ", "New: ") + latest() + T(" · Intro para descargar", " · Enter to download");
	case State::Downloading: return T("Descargando ", "Downloading ") + std::to_string(progress()) + " %";
	case State::Ready: return T("Intro: instalar y reiniciar", "Enter: install and restart");
	case State::Failed: {
		std::lock_guard<std::mutex> _(mtx);
		return T("Sin conexión con GitHub (", "No connection to GitHub (") + err + ")";
	}
	}
	return "";
}

} // namespace updater
