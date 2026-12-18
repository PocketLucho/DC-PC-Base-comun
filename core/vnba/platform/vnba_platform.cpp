// VIRTUA NBA - RECOMP: platform layer of the project's runtime (phase 2, milestone 6). Replaces
// Flycast's core/linux (common, context, posix_vmem, unwind_info), core/windows (fault_handler,
// win_vmem, unwind_info) and hw/mem/mem_watch.cpp, and the page locking of its block manager.
//
// The only platform service the emulation needs is write protection of memory pages:
//  - The recompiled game code is checked against the RAM it came from. Virtua NBA overwrites
//    code at run time (overlays), so the AOT executor write-protects the 4 KB RAM pages holding
//    code it has verified; a write there faults, the handler hands the page to the executor
//    (aot_ram_write_hook: it unlocks the page and notes the change) and the write is retried.
//  - Video RAM protection (texture caches watching writes): the API is kept, nothing uses it.
// Flycast's handler also rewrote memory accesses of its JIT and watched RAM for network
// rollback; the runtime has neither.
#include "types.h"
#include "oslib/oslib.h"
#include "oslib/virtmem.h"
#include "hw/sh4/sh4_mem.h"
#include <cstdlib>
#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>
#ifdef __linux__
#include <pthread.h>
#endif
#endif

// set by the AOT executor while it tracks RAM pages: true if it took the write
bool (*aot_ram_write_hook)(u32 addr);

namespace {

// a write fault in guest RAM: the executor unlocks the page (or, if it is not tracking, the
// page is simply unlocked)
bool ramWriteFault(void *address)
{
	const uintptr_t offset = (uintptr_t)address - (uintptr_t)&mem_b[0];
	if (offset >= RAM_SIZE)
		return false;
	if (aot_ram_write_hook != nullptr && aot_ram_write_hook((u32)offset))
		return true;
	virtmem::region_unlock(&mem_b[offset & ~(u32)(PAGE_SIZE - 1)], PAGE_SIZE);
	return true;
}

#ifdef _WIN32
PVOID handlerHandle;

LONG WINAPI exceptionHandler(EXCEPTION_POINTERS *ep)
{
	const EXCEPTION_RECORD *er = ep->ExceptionRecord;
	if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2
			&& er->ExceptionInformation[0] == 1		// a write
			&& ramWriteFault((void *)er->ExceptionInformation[1]))
		return EXCEPTION_CONTINUE_EXECUTION;
	return EXCEPTION_CONTINUE_SEARCH;
}
#else
struct sigaction previousSegv;
#ifdef __APPLE__
struct sigaction previousBus;
#endif

void faultHandler(int sig, siginfo_t *si, void *context)
{
	if (ramWriteFault(si->si_addr))
		return;
	// not ours: the previous handler, or the default action
	const struct sigaction& prev =
#ifdef __APPLE__
		sig == SIGBUS ? previousBus :
#endif
		previousSegv;
	if ((prev.sa_flags & SA_SIGINFO) && prev.sa_sigaction != nullptr)
		prev.sa_sigaction(sig, si, context);
	else if (prev.sa_handler != SIG_DFL && prev.sa_handler != SIG_IGN && prev.sa_handler != nullptr)
		prev.sa_handler(sig);
	else {
		signal(sig, SIG_DFL);
		raise(sig);
	}
}
#endif

} // namespace

void os_InstallFaultHandler()
{
#ifdef _WIN32
	if (handlerHandle == nullptr)
		handlerHandle = AddVectoredExceptionHandler(1, exceptionHandler);
#else
	struct sigaction act;
	memset(&act, 0, sizeof(act));
	act.sa_handler = SIG_IGN;
	sigaction(SIGPIPE, &act, nullptr);
	act.sa_sigaction = faultHandler;
	sigemptyset(&act.sa_mask);
	act.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &act, &previousSegv);
#ifdef __APPLE__
	sigaction(SIGBUS, &act, &previousBus);
#endif
#endif
}

void os_UninstallFaultHandler()
{
#ifdef _WIN32
	if (handlerHandle != nullptr)
		RemoveVectoredExceptionHandler(handlerHandle);
	handlerHandle = nullptr;
#else
	sigaction(SIGSEGV, &previousSegv, nullptr);
#ifdef __APPLE__
	sigaction(SIGBUS, &previousBus, nullptr);
#endif
#endif
}

void os_SetThreadName(const char *name)
{
#if defined(__linux__)
	char n[16];		// the kernel keeps 15 characters
	strncpy(n, name, sizeof(n) - 1);
	n[sizeof(n) - 1] = 0;
	pthread_setname_np(pthread_self(), n);
#else
	(void)name;
#endif
}

[[noreturn]] void os_DebugBreak()
{
	abort();
}

namespace virtmem {

// read-only / read-write pages
bool region_lock(void *start, std::size_t len)
{
#ifdef _WIN32
	DWORD old;
	return VirtualProtect(start, len, PAGE_READONLY, &old) != 0;
#else
	return mprotect(start, len, PROT_READ) == 0;
#endif
}

bool region_unlock(void *start, std::size_t len)
{
#ifdef _WIN32
	DWORD old;
	return VirtualProtect(start, len, PAGE_READWRITE, &old) != 0;
#else
	return mprotect(start, len, PROT_READ | PROT_WRITE) == 0;
#endif
}

} // namespace virtmem

// RAM page locks of the AOT executor (Flycast's block manager API)
void bm_LockPage(u32 addr, u32 size)
{
	virtmem::region_lock(&mem_b[addr & (RAM_MASK - PAGE_MASK)], size);
}

void bm_UnlockPage(u32 addr, u32 size)
{
	virtmem::region_unlock(&mem_b[addr & (RAM_MASK - PAGE_MASK)], size);
}
