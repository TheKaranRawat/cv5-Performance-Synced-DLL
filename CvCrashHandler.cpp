#include "CvGameCoreDLLPCH.h"
#include "CvCrashHandler.h"
#include "CvGlobals.h"
#include "CvGame.h"
#include <dbghelp.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <signal.h>
#include <stdarg.h>
#include <eh.h>
#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "psapi.lib")
#pragma warning(disable : 4996) // fopen/ctime/strcpy deprecation warnings

// ---- Settings ---------------------------------------------------------------------------
// 1 = also write a CrashDump_<timestamp>.dmp next to the log (tens of MB each, but lets you open
//     the crash in Visual Studio and inspect variables). 0 = text log only.
#define CRASH_WRITE_MINIDUMP 0

// Where players should send the screenshot of the crash popup.
// Put your Discord invite link in CRASH_SUPPORT_LINK (leave it "" to show only the name).
#define CRASH_SUPPORT_NAME "the mod's Discord server"
#define CRASH_SUPPORT_LINK "" // e.g. "https://discord.gg/yourinvite"
// -----------------------------------------------------------------------------------------

// Custom exception code used for abort()/terminate() reports
#define CRASH_CODE_ABORT 0xE0000001

// ===========================================================================
// State
// ===========================================================================
static LPTOP_LEVEL_EXCEPTION_FILTER s_prevFilter = NULL;
static PVOID s_vehHandle = NULL;
static HMODULE s_hSelf = NULL;
static char s_dllPath[MAX_PATH] = "";
static char s_dllDir[MAX_PATH] = ""; // where the DLL (and its PDB) live
static char s_outDir[MAX_PATH] = ""; // where CrashLog.txt / dumps are written

static volatile LONG s_reporting = 0;  // a report is being written right now
static volatile LONG s_vehReports = 0; // how many first-chance reports so far
// Facts collected while the report is written; used for the "possible sources" text and the popup
struct CrashSummary
{
	bool haveTop; // a game-DLL function was found in the stack
	char topFunc[160];
	char topFile[96];
	int topLine;
	bool haveGame;
	int turn;
	int player;
	int availVirtualMB; // -1 = unknown
	int faultKind;		// 0 = game DLL, 1 = game EXE, 2 = something else
	char faultWhere[MAX_PATH + 32];
};
static CrashSummary s_sum;

static bool IsOurDll(void *addr); // defined further down

static bool IsGameExe(void *addr)
{
	HMODULE m = NULL;
	if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
							(LPCSTR)addr, &m) ||
		!m)
		return false;
	return m == GetModuleHandleA(NULL);
}

static void Appendf(char *buf, size_t cap, const char *fmt, ...)
{
	size_t len = strlen(buf);
	if (len + 1 >= cap)
		return;
	va_list ap;
	va_start(ap, fmt);
	_vsnprintf(buf + len, cap - len - 1, fmt, ap);
	va_end(ap);
	buf[cap - 1] = 0;
}

static DWORD s_crashTid = 0; // thread that crashed (so "Doing:" shows ITS last crumb, not another thread's)
static void *s_lastAddr = NULL;
static DWORD s_lastCode = 0;
static DWORD s_lastTick = 0;

static void BuildPath(char *out, size_t n, const char *name)
{
	if (s_outDir[0])
		_snprintf(out, n, "%s\\%s", s_outDir, name);
	else
		_snprintf(out, n, "%s", name);
	out[n - 1] = 0;
}

// ===========================================================================
// Breadcrumbs
// ===========================================================================
struct Crumb
{
	const char *where;
	const char *what;
	int a, b, c;
	DWORD tick;
	DWORD tid;
};

static const LONG CRUMB_COUNT = 512; // must be a power of two (big enough that per-unit crumbs don't push out the per-player ones)
static Crumb s_crumbs[CRUMB_COUNT];
static volatile LONG s_crumbNext = 0;

void CrashBreadcrumb(const char *where, const char *what, int a, int b, int c)
{
	LONG i = InterlockedIncrement(&s_crumbNext) - 1;
	Crumb &cr = s_crumbs[i & (CRUMB_COUNT - 1)];
	cr.where = where;
	cr.what = what;
	cr.a = a;
	cr.b = b;
	cr.c = c;
	cr.tid = GetCurrentThreadId();
	cr.tick = GetTickCount();
}

static void WriteBreadcrumbs(FILE *f)
{
	LONG next = s_crumbNext;
	LONG count = next < CRUMB_COUNT ? next : CRUMB_COUNT;
	LONG show = count < 48 ? count : 48;
	DWORD nowTick = GetTickCount();

	fprintf(f, "\n--- Recent activity (newest first, %d of %d recorded) ---\n", (int)show, (int)next);
	if (show == 0)
	{
		fprintf(f, "  (none recorded - add CRASH_CRUMB(...) calls to the code to fill this in)\n");
		return;
	}
	for (LONG k = 0; k < show; k++)
	{
		const Crumb &cr = s_crumbs[(next - 1 - k) & (CRUMB_COUNT - 1)];
		fprintf(f, "  -%4lu ms  [thr %lu]  %s : %s", (unsigned long)(nowTick - cr.tick), (unsigned long)cr.tid,
				cr.where ? cr.where : "?", cr.what ? cr.what : "?");
		if (cr.a != -1 || cr.b != -1 || cr.c != -1)
			fprintf(f, "  (%d, %d, %d)", cr.a, cr.b, cr.c);
		fprintf(f, "\n");
	}
}

// ===========================================================================
// Helpers
// ===========================================================================
static const char *ExceptionName(DWORD code)
{
	switch (code)
	{
	case EXCEPTION_ACCESS_VIOLATION:
		return "ACCESS_VIOLATION";
	case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
		return "ARRAY_BOUNDS_EXCEEDED";
	case EXCEPTION_INT_DIVIDE_BY_ZERO:
		return "INT_DIVIDE_BY_ZERO";
	case EXCEPTION_FLT_DIVIDE_BY_ZERO:
		return "FLT_DIVIDE_BY_ZERO";
	case EXCEPTION_STACK_OVERFLOW:
		return "STACK_OVERFLOW";
	case EXCEPTION_ILLEGAL_INSTRUCTION:
		return "ILLEGAL_INSTRUCTION";
	case EXCEPTION_IN_PAGE_ERROR:
		return "IN_PAGE_ERROR";
	case EXCEPTION_PRIV_INSTRUCTION:
		return "PRIV_INSTRUCTION";
	case EXCEPTION_BREAKPOINT:
		return "BREAKPOINT (DebugBreak / failed assert)";
	case 0xC0000374:
		return "HEAP_CORRUPTION";
	case 0xC0000409:
		return "STACK_BUFFER_OVERRUN / FAST_FAIL";
	case 0xE06D7363:
		return "UNCAUGHT C++ EXCEPTION (throw)";
	case CRASH_CODE_ABORT:
		return "abort() / std::terminate() CALLED";
	default:
		return "UNKNOWN";
	}
}

static const char *ExceptionHint(DWORD code)
{
	switch (code)
	{
	case EXCEPTION_STACK_OVERFLOW:
		return "Infinite or very deep recursion. Look for the same function(s) repeating in the stack trace.";
	case 0xC0000374:
		return "The heap was corrupted EARLIER (buffer overrun / double free). The crash site is where it was noticed, not where it was caused.";
	case 0xC0000409:
		return "A stack buffer overrun or fast-fail check tripped. Look for a local array being written past its end.";
	case 0xE06D7363:
		return "Something threw a C++ exception that nobody caught. If memory was low (see below), it is probably std::bad_alloc.";
	case CRASH_CODE_ABORT:
		return "The program deliberately killed itself. The stack trace below shows who called abort()/terminate (usually a failed internal check or an uncaught C++ exception).";
	case EXCEPTION_INT_DIVIDE_BY_ZERO:
		return "Integer division or modulo by zero. Check the divisor in the top frame.";
	case EXCEPTION_ILLEGAL_INSTRUCTION:
		return "Execution jumped into garbage (corrupted function pointer / vtable / stack) or a DLL version mismatch.";
	case EXCEPTION_IN_PAGE_ERROR:
		return "A file-backed page could not be read (damaged/removed DLL or disk error).";
	default:
		return NULL;
	}
}

static const char *AccessHint(ULONG_PTR addr)
{
	if (addr < 0x10000)
		return "NULL pointer dereference. The number above is the offset of the member that was accessed.";
	if (addr >= 0xFEEE0000 && addr < 0xFEEF0000)
		return "Memory that was already freed (0xFEEEFEEE heap fill). Use-after-free.";
	if (addr >= 0xDDDD0000 && addr < 0xDDDE0000)
		return "Memory that was already freed (0xDDDDDDDD CRT fill). Use-after-free.";
	if (addr >= 0xCDCD0000 && addr < 0xCDCE0000)
		return "Uninitialized memory (0xCDCDCDCD). A pointer was used before being set.";
	if (addr >= 0xBAAD0000 && addr < 0xBAAE0000)
		return "Uninitialized heap memory (0xBAADF00D). A pointer was used before being set.";
	if (addr >= 0xFDFD0000 && addr < 0xFDFE0000)
		return "Buffer overrun guard bytes (0xFDFDFDFD). Something wrote past the end/start of an allocation.";
	return NULL;
}

// "SomeModule.dll+0x1234" for an address
static void DescribeAddress(DWORD64 addr, char *out, size_t n)
{
	HMODULE m = NULL;
	if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
						   (LPCSTR)(ULONG_PTR)addr, &m) &&
		m)
	{
		char path[MAX_PATH] = "";
		GetModuleFileNameA(m, path, MAX_PATH);
		const char *base = strrchr(path, '\\');
		base = base ? base + 1 : path;
		_snprintf(out, n, "%s+0x%X", base, (unsigned)(addr - (DWORD64)(ULONG_PTR)m));
	}
	else
	{
		_snprintf(out, n, "(unknown module)");
	}
	out[n - 1] = 0;
}

// Reads game state. Kept free of C++ objects with destructors so __try is legal.
// The game object may itself be corrupted, hence the SEH guard.
static void WriteGameState(FILE *f)
{
	fprintf(f, "\n--- Game state ---\n");
	__try
	{
		CvGame &game = GC.getGame();
		s_sum.turn = (int)game.getGameTurn();
		s_sum.player = (int)game.getActivePlayer();
		s_sum.haveGame = true;
		fprintf(f, "Game turn:      %d\n", s_sum.turn);
		fprintf(f, "Active player:  %d\n", s_sum.player);
		// Add more here if you want, e.g.:
		//   fprintf(f, "Alive civs:  %d\n", (int)game.countCivPlayersAlive());
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		fprintf(f, "(game object not readable - may not be loaded yet, or is corrupted)\n");
	}
}

static void WriteSystemInfo(FILE *f)
{
	fprintf(f, "\n--- Memory (32-bit Civ5 crashes from running out of address space are common) ---\n");

	MEMORYSTATUSEX ms;
	memset(&ms, 0, sizeof(ms));
	ms.dwLength = sizeof(ms);
	if (GlobalMemoryStatusEx(&ms))
	{
		s_sum.availVirtualMB = (int)(ms.ullAvailVirtual / (1024 * 1024));
		fprintf(f, "Process address space free: %u MB of %u MB\n",
				(unsigned)(ms.ullAvailVirtual / (1024 * 1024)), (unsigned)(ms.ullTotalVirtual / (1024 * 1024)));
		fprintf(f, "System RAM free:            %u MB of %u MB\n",
				(unsigned)(ms.ullAvailPhys / (1024 * 1024)), (unsigned)(ms.ullTotalPhys / (1024 * 1024)));
	}

	PROCESS_MEMORY_COUNTERS pmc;
	memset(&pmc, 0, sizeof(pmc));
	pmc.cb = sizeof(pmc);
	if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
	{
		fprintf(f, "Process working set:        %u MB (peak %u MB)\n",
				(unsigned)(pmc.WorkingSetSize / (1024 * 1024)), (unsigned)(pmc.PeakWorkingSetSize / (1024 * 1024)));
		fprintf(f, "Process committed memory:   %u MB\n", (unsigned)(pmc.PagefileUsage / (1024 * 1024)));
	}
	if (ms.dwLength == sizeof(ms) && ms.ullAvailVirtual < 150ull * 1024 * 1024)
		fprintf(f, "WARNING: very little address space left - this crash is probably out-of-memory.\n");
}

static void WriteModuleList(FILE *f)
{
	fprintf(f, "\n--- Loaded modules (look for overlays, mod DLLs, antivirus hooks) ---\n");
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
	if (snap == INVALID_HANDLE_VALUE)
	{
		fprintf(f, "(could not enumerate modules)\n");
		return;
	}
	MODULEENTRY32 me;
	memset(&me, 0, sizeof(me));
	me.dwSize = sizeof(me);
	if (Module32First(snap, &me))
	{
		do
		{
			fprintf(f, "  0x%p  %8u bytes  %s\n", (void *)me.modBaseAddr, (unsigned)me.modBaseSize, me.szExePath);
		} while (Module32Next(snap, &me));
	}
	CloseHandle(snap);
}

// Prints one stack frame. If the "symbol" is only the nearest export far away (typical for
// the game EXE, which ships without symbols), say so instead of printing a misleading name.
// index < 0 marks entries from the raw stack scan.
static void WriteFrame(FILE *f, HANDLE proc, DWORD64 addr, int index)
{
	char tag[16];
	if (index >= 0)
		_snprintf(tag, sizeof(tag), "#%-2d", index);
	else
		_snprintf(tag, sizeof(tag), " ->");
	tag[sizeof(tag) - 1] = 0;

	char where[MAX_PATH + 32];
	DescribeAddress(addr, where, sizeof(where));

	char buf[sizeof(SYMBOL_INFO) + 256];
	memset(buf, 0, sizeof(buf));
	SYMBOL_INFO *sym = (SYMBOL_INFO *)buf;
	sym->SizeOfStruct = sizeof(SYMBOL_INFO);
	sym->MaxNameLen = 255;
	DWORD64 disp = 0;

	if (SymFromAddr(proc, addr, &disp, sym))
	{
		IMAGEHLP_LINE64 line;
		memset(&line, 0, sizeof(line));
		line.SizeOfStruct = sizeof(line);
		DWORD ld = 0;
		if (SymGetLineFromAddr64(proc, addr, &ld, &line))
		{
			if (!s_sum.haveTop && IsOurDll((void *)(ULONG_PTR)addr))
			{
				s_sum.haveTop = true;
				strncpy(s_sum.topFunc, sym->Name, sizeof(s_sum.topFunc) - 1);
				const char *b = strrchr(line.FileName, '\\');
				strncpy(s_sum.topFile, b ? b + 1 : line.FileName, sizeof(s_sum.topFile) - 1);
				s_sum.topLine = (int)line.LineNumber;
			}
			fprintf(f, "  %s %s\n        at %s:%lu   [%s]\n", tag, sym->Name, line.FileName, line.LineNumber, where);
		}
		else if (disp > 0x2000)
			fprintf(f, "  %s 0x%p   [%s]   (no symbols; nearest export '%s' is 0x%X bytes away, so ignore that name)\n",
					tag, (void *)(ULONG_PTR)addr, where, sym->Name, (unsigned)disp);
		else
		{
			if (!s_sum.haveTop && IsOurDll((void *)(ULONG_PTR)addr))
			{
				s_sum.haveTop = true;
				strncpy(s_sum.topFunc, sym->Name, sizeof(s_sum.topFunc) - 1);
			}
			fprintf(f, "  %s %s +0x%X   [%s]\n", tag, sym->Name, (unsigned)disp, where);
		}
	}
	else
	{
		fprintf(f, "  %s 0x%p   [%s]   (no symbols)\n", tag, (void *)(ULONG_PTR)addr, where);
	}
}

#ifdef _M_IX86
// Does the code just before 'p' look like a CALL instruction? (i.e. is p a plausible return address)
static bool LooksLikeReturnAddress(const BYTE *p)
{
	__try
	{
		if (p[-5] == 0xE8)
			return true; // call rel32
		if (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10)
			return true; // call reg
		if (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10)
			return true; // call [reg+disp8] / SIB
		if (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10)
			return true; // call [disp32] / [reg+disp32]
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
	}
	return false;
}
#endif

// The normal stack walk often stops early inside the game EXE (no symbols / no frame pointers).
// This scans the raw stack for return addresses that point into OUR DLL, which shows which of
// our functions were active when the crash happened.
static void WriteDllCallersFromStack(FILE *f, HANDLE proc, EXCEPTION_POINTERS *ep)
{
#ifdef _M_IX86
	MODULEINFO mi;
	memset(&mi, 0, sizeof(mi));
	if (!s_hSelf || !GetModuleInformation(proc, s_hSelf, &mi, sizeof(mi)))
		return;

	DWORD base = (DWORD)(ULONG_PTR)mi.lpBaseOfDll;
	DWORD end = base + mi.SizeOfImage;

	fprintf(f, "\n--- Game DLL functions found on the stack ---\n");
	fprintf(f, "(use this when the trace above stops early: likely callers, innermost first)\n");

	const DWORD *sp = (const DWORD *)(ULONG_PTR)ep->ContextRecord->Esp;
	DWORD found[12];
	int n = 0;

	__try
	{
		for (int i = 0; i < 8192 && n < 12; i++) // scan up to 32 KB of stack
		{
			DWORD v = sp[i];
			if (v > base && v < end && LooksLikeReturnAddress((const BYTE *)(ULONG_PTR)v))
			{
				bool dup = false;
				for (int k = 0; k < n; k++)
					if (found[k] == v)
					{
						dup = true;
						break;
					}
				if (!dup)
					found[n++] = v;
			}
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		// ran off the end of the stack: fine
	}

	if (n == 0)
	{
		fprintf(f, "  (none - the crash did not happen inside a call made from the game DLL)\n");
		return;
	}
	for (int k = 0; k < n; k++)
		WriteFrame(f, proc, found[k], -1);
#endif
}

static void WriteStackTrace(FILE *f, EXCEPTION_POINTERS *ep, DWORD crashedTid)
{
	fprintf(f, "\n--- Stack trace (top = where it crashed) ---\n");

	HANDLE proc = GetCurrentProcess();
	HANDLE thread = OpenThread(THREAD_ALL_ACCESS, FALSE, crashedTid);

	SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
	if (!SymInitialize(proc, s_dllDir[0] ? s_dllDir : NULL, TRUE))
		SymSetSearchPath(proc, s_dllDir); // already initialised by the game: just point it at our PDB folder
	SymRefreshModuleList(proc);

	CONTEXT ctx = *ep->ContextRecord;
	STACKFRAME64 sf;
	memset(&sf, 0, sizeof(sf));
#ifdef _M_IX86
	DWORD machine = IMAGE_FILE_MACHINE_I386;
	sf.AddrPC.Offset = ctx.Eip;
	sf.AddrFrame.Offset = ctx.Ebp;
	sf.AddrStack.Offset = ctx.Esp;
#else
	DWORD machine = IMAGE_FILE_MACHINE_AMD64;
	sf.AddrPC.Offset = ctx.Rip;
	sf.AddrFrame.Offset = ctx.Rbp;
	sf.AddrStack.Offset = ctx.Rsp;
#endif
	sf.AddrPC.Mode = sf.AddrFrame.Mode = sf.AddrStack.Mode = AddrModeFlat;

	for (int i = 0; i < 60; i++)
	{
		if (!StackWalk64(machine, proc, thread, &sf, &ctx, NULL,
						 SymFunctionTableAccess64, SymGetModuleBase64, NULL))
			break;
		if (sf.AddrPC.Offset == 0)
			break;

		WriteFrame(f, proc, sf.AddrPC.Offset, i);
	}

	if (thread)
		CloseHandle(thread);

	WriteDllCallersFromStack(f, proc, ep);
}

static void WriteMiniDump(EXCEPTION_POINTERS *ep, DWORD crashedTid, const char *stamp, FILE *log)
{
	char name[64];
	_snprintf(name, sizeof(name), "CrashDump_%s.dmp", stamp);
	name[sizeof(name) - 1] = 0;
	char path[MAX_PATH];
	BuildPath(path, sizeof(path), name);

	HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
	{
		fprintf(log, "\nMinidump: could not create %s\n", path);
		return;
	}

	MINIDUMP_EXCEPTION_INFORMATION mei;
	mei.ThreadId = crashedTid;
	mei.ExceptionPointers = ep;
	mei.ClientPointers = FALSE;

	MINIDUMP_TYPE type = (MINIDUMP_TYPE)(MiniDumpNormal | MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithDataSegs);
	BOOL ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), h, type, &mei, NULL, NULL);
	CloseHandle(h);

	if (ok)
		fprintf(log, "\nMinidump written: %s\n  (open it in Visual Studio -> Debug with Native Only; keep the matching .pdb and source)\n", path);
	else
		fprintf(log, "\nMinidump FAILED (error %lu): %s\n", GetLastError(), path);
}

// ===========================================================================
// The crash report (runs on its own thread so it still works after a stack overflow)
// ===========================================================================
// ---- Plain-language text for the popup and the "possible sources" section ----------------
static const char *PopupCause(const EXCEPTION_RECORD *er)
{
	DWORD code = er->ExceptionCode;
	if (code == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
	{
		ULONG_PTR a = er->ExceptionInformation[1];
		if (a < 0x10000)
			return "A missing (NULL) object was used, e.g. a unit, city or player that no longer exists.";
		if ((a >= 0xFEEE0000 && a < 0xFEEF0000) || (a >= 0xDDDD0000 && a < 0xDDDE0000))
			return "An object was used after it had already been deleted.";
		if ((a >= 0xCDCD0000 && a < 0xCDCE0000) || (a >= 0xBAAD0000 && a < 0xBAAE0000))
			return "A value was used before it was ever set.";
		return "Invalid memory was accessed (a bad pointer or corrupted data).";
	}
	switch (code)
	{
	case EXCEPTION_STACK_OVERFLOW:
		return "A function keeps calling itself without stopping (runaway recursion).";
	case EXCEPTION_INT_DIVIDE_BY_ZERO:
		return "The code divided a number by zero.";
	case EXCEPTION_ILLEGAL_INSTRUCTION:
		return "The program jumped into invalid code (corrupted data or a mismatched DLL version).";
	case 0xC0000374:
		return "Memory was corrupted earlier; the real cause may be somewhere else.";
	case 0xC0000409:
		return "A memory buffer was overrun (data written past its end).";
	case 0xE06D7363:
		return "An error was thrown that nothing handled (often caused by running out of memory).";
	case CRASH_CODE_ABORT:
		return "The game stopped itself on purpose after an internal error.";
	default:
		return "An unexpected error occurred.";
	}
}

static void BuildSources(char *out, size_t n, const EXCEPTION_RECORD *er)
{
	out[0] = 0;
	Appendf(out, n, "- %s", PopupCause(er));
	if (er->ExceptionCode != CRASH_CODE_ABORT)
	{
		if (s_sum.faultKind == 0)
			Appendf(out, n, "\n- The error is in the mod's own game code (the DLL), so it is most likely a bug there.");
		else if (s_sum.faultKind == 1)
			Appendf(out, n, "\n- The error is inside the base game. It may be triggered by bad mod data, or by what the mod's code passed to it.");
		else
			Appendf(out, n, "\n- The error is in another program or driver (overlay, graphics driver, antivirus...).");
	}
	if (s_sum.availVirtualMB >= 0 && s_sum.availVirtualMB < 200)
		Appendf(out, n, "\n- The game is almost out of memory (%d MB free), which can cause crashes.", s_sum.availVirtualMB);
}

static void LastCrumbText(char *out, size_t n)
{
	out[0] = 0;
	LONG next = s_crumbNext;
	LONG count = next < CRUMB_COUNT ? next : CRUMB_COUNT;
	for (LONG k = 0; k < count; k++)
	{
		const Crumb &cr = s_crumbs[(next - 1 - k) & (CRUMB_COUNT - 1)];
		if (cr.tid != s_crashTid)
			continue;
		Appendf(out, n, "%s", cr.where ? cr.where : "?");
		if (cr.a != -1 || cr.b != -1 || cr.c != -1)
			Appendf(out, n, " (%d, %d, %d)", cr.a, cr.b, cr.c);
		return;
	}
}

static void BuildPopupMessage(char *msg, size_t n, const EXCEPTION_RECORD *er, bool firstChance, const char *logPath)
{
	msg[0] = 0;
	Appendf(msg, n, "%s\n\n", firstChance ? "Error caught in the game DLL (the game may keep running)" : "Civ5 crashed");

	// What happened
	if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
	{
		const char *op[] = {"read from", "write to", "run code at"};
		ULONG_PTR kind = er->ExceptionInformation[0];
		Appendf(msg, n, "What:   %s - tried to %s address 0x%p\n", ExceptionName(er->ExceptionCode),
				kind < 3 ? op[kind] : "access", (void *)er->ExceptionInformation[1]);
	}
	else
		Appendf(msg, n, "What:   %s (0x%08X)\n", ExceptionName(er->ExceptionCode), (unsigned)er->ExceptionCode);

	// Where
	char top[320];
	top[0] = 0;
	if (s_sum.haveTop)
	{
		if (s_sum.topFile[0])
			Appendf(top, sizeof(top), "%s (%s:%d)", s_sum.topFunc, s_sum.topFile, s_sum.topLine);
		else
			Appendf(top, sizeof(top), "%s", s_sum.topFunc);
	}
	if (s_sum.faultKind == 0 && s_sum.haveTop)
		Appendf(msg, n, "Where:  %s\n", top);
	else
	{
		Appendf(msg, n, "Where:  %s\n", s_sum.faultWhere);
		if (s_sum.haveTop)
			Appendf(msg, n, "Called from: %s\n", top);
	}

	if (s_sum.haveGame)
		Appendf(msg, n, "Turn:   %d      Active player: %d\n", s_sum.turn, s_sum.player);

	char crumb[160];
	LastCrumbText(crumb, sizeof(crumb));
	if (crumb[0])
		Appendf(msg, n, "Doing:  %s\n", crumb);

	// Possible sources
	char sources[1024];
	BuildSources(sources, sizeof(sources), er);
	Appendf(msg, n, "\nPossible sources:\n%s\n", sources);

	// Ask for a screenshot
	Appendf(msg, n, "\nPLEASE take a screenshot of this window and share it on %s", CRASH_SUPPORT_NAME);
	if (CRASH_SUPPORT_LINK[0])
		Appendf(msg, n, " (%s)", CRASH_SUPPORT_LINK);
	Appendf(msg, n, ", with a note of what you were doing.\n\nFull report: %s", logPath);
}

struct CrashJob
{
	EXCEPTION_POINTERS *ep;
	DWORD crashedTid;
	const char *source;
};

static DWORD WINAPI CrashReportThread(LPVOID param)
{
	CrashJob *job = (CrashJob *)param;
	EXCEPTION_POINTERS *ep = job->ep;
	EXCEPTION_RECORD *er = ep->ExceptionRecord;

	char logPath[MAX_PATH];
	BuildPath(logPath, sizeof(logPath), "CrashLog.txt");

	FILE *f = fopen(logPath, "a");
	if (!f)
		return 0;

	memset(&s_sum, 0, sizeof(s_sum));
	s_crashTid = job->crashedTid;
	s_sum.availVirtualMB = -1;

	time_t now = time(NULL);
	char stamp[32];
	strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", localtime(&now));

	fprintf(f, "\n==========================================================================\n");
	fprintf(f, "CIV5 CRASH  %s", ctime(&now));
	fprintf(f, "==========================================================================\n");
	fprintf(f, "Game DLL:  %s\n", s_dllPath);
	fprintf(f, "Thread:    %lu\n", (unsigned long)job->crashedTid);
	fprintf(f, "Caught by: %s\n", job->source ? job->source : "?");

	// ---- What happened ----
	fprintf(f, "\n--- What happened ---\n");
	fprintf(f, "Exception: 0x%08X  %s\n", (unsigned)er->ExceptionCode, ExceptionName(er->ExceptionCode));

	char where[MAX_PATH + 32];
	DescribeAddress((DWORD64)(ULONG_PTR)er->ExceptionAddress, where, sizeof(where));
	fprintf(f, "Address:   0x%p   [%s]\n", er->ExceptionAddress, where);
	strncpy(s_sum.faultWhere, where, sizeof(s_sum.faultWhere) - 1);
	s_sum.faultKind = IsOurDll(er->ExceptionAddress) ? 0 : (IsGameExe(er->ExceptionAddress) ? 1 : 2);

	if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
	{
		const char *op[] = {"READ from", "WRITE to", "EXECUTE (jump to)"};
		ULONG_PTR kind = er->ExceptionInformation[0];
		ULONG_PTR addr = er->ExceptionInformation[1];
		fprintf(f, "Cause:     tried to %s address 0x%p\n", kind < 3 ? op[kind] : "access", (void *)addr);
		const char *h = AccessHint(addr);
		if (h)
			fprintf(f, "Likely:    %s\n", h);
		if (kind == 2)
			fprintf(f, "Likely:    Called/jumped to a bad function pointer or corrupted vtable (stack or object was overwritten).\n");
	}
	else
	{
		const char *h = ExceptionHint(er->ExceptionCode);
		if (h)
			fprintf(f, "Likely:    %s\n", h);
	}

	// ---- Registers ----
	fprintf(f, "\n--- Registers ---\n");
	const CONTEXT *c = ep->ContextRecord;
#ifdef _M_IX86
	fprintf(f, "EAX=%08X EBX=%08X ECX=%08X EDX=%08X\n", c->Eax, c->Ebx, c->Ecx, c->Edx);
	fprintf(f, "ESI=%08X EDI=%08X EBP=%08X ESP=%08X\n", c->Esi, c->Edi, c->Ebp, c->Esp);
	fprintf(f, "EIP=%08X EFLAGS=%08X\n", c->Eip, c->EFlags);
	fprintf(f, "(A register holding 0 or a tiny number is often the NULL pointer that was dereferenced)\n");
#else
	fprintf(f, "RIP=%p RSP=%p RBP=%p\n", (void *)c->Rip, (void *)c->Rsp, (void *)c->Rbp);
#endif

	WriteGameState(f);
	WriteBreadcrumbs(f);
	WriteStackTrace(f, ep, job->crashedTid);
	WriteSystemInfo(f);

	char sources[1024];
	BuildSources(sources, sizeof(sources), er);
	fprintf(f, "\n--- Possible sources of this crash ---\n%s\n", sources);

	WriteModuleList(f);
	if (CRASH_WRITE_MINIDUMP)
		WriteMiniDump(ep, job->crashedTid, stamp, f);
	else
		fprintf(f, "\nMinidump: disabled (set CRASH_WRITE_MINIDUMP to 1 in CvCrashHandler.cpp to enable)\n");

	fprintf(f, "\n");
	fclose(f);

	char msg[3072];
	bool firstChance = (job->source && strstr(job->source, "vectored") != NULL);
	BuildPopupMessage(msg, sizeof(msg), er, firstChance, logPath);

	// The Civ5 headers exclude the Windows UI declarations (no MessageBoxA / MB_* here),
	// so load it at runtime. 0x10 = MB_ICONERROR, 0x40000 = MB_TOPMOST (MB_OK = 0).
	typedef int(WINAPI * MessageBoxA_t)(HWND, LPCSTR, LPCSTR, UINT);
	HMODULE user32 = LoadLibraryA("user32.dll");
	if (user32)
	{
		MessageBoxA_t pMessageBoxA = (MessageBoxA_t)GetProcAddress(user32, "MessageBoxA");
		if (pMessageBoxA)
			pMessageBoxA(NULL, msg, "Crash", 0x00000000 | 0x00000010 | 0x00040000);
	}
	return 0;
}

// Writes one full report. The crashed thread waits here while a helper thread does the work.
static void RunCrashReport(EXCEPTION_POINTERS *ep, const char *source)
{
	void *addr = ep->ExceptionRecord->ExceptionAddress;
	DWORD code = ep->ExceptionRecord->ExceptionCode;

	// Same exception already reported (e.g. first by the vectored handler, now by the unhandled filter)
	if (s_lastAddr == addr && s_lastCode == code && (GetTickCount() - s_lastTick) < 30000)
		return;

	// Never report while already reporting (the report code itself must not recurse)
	if (InterlockedExchange(&s_reporting, 1))
		return;

	s_lastAddr = addr;
	s_lastCode = code;
	s_lastTick = GetTickCount();

	CrashJob job;
	job.ep = ep;
	job.crashedTid = GetCurrentThreadId();
	job.source = source;

	HANDLE t = CreateThread(NULL, 0, CrashReportThread, &job, 0, NULL);
	if (t)
	{
		WaitForSingleObject(t, 600000); // long, so the popup can be read
		CloseHandle(t);
	}

	InterlockedExchange(&s_reporting, 0);
}

// ---- Path 1: classic unhandled-exception filter -------------------------------------------
static LONG WINAPI CrashFilter(EXCEPTION_POINTERS *ep)
{
	RunCrashReport(ep, "unhandled exception filter");
	return EXCEPTION_CONTINUE_SEARCH; // let the game's normal crash handling continue
}

// ---- Path 2: vectored handler - sees fatal exceptions BEFORE the game's own handlers -------
// Limited to exceptions that happen inside THIS DLL. The game EXE, the Steam wrapper layer, drivers
// and overlays all raise and handle exceptions on purpose, which would cause false reports.
// Real fatal crashes anywhere (including the EXE) are still reported by the unhandled filter.
static bool IsOurDll(void *addr)
{
	HMODULE m = NULL;
	if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
							(LPCSTR)addr, &m) ||
		!m)
		return false;
	return m == s_hSelf;
}

static LONG CALLBACK CrashVeh(EXCEPTION_POINTERS *ep)
{
	if (s_reporting)
		return EXCEPTION_CONTINUE_SEARCH;

	switch (ep->ExceptionRecord->ExceptionCode)
	{
	case EXCEPTION_ACCESS_VIOLATION:
	case EXCEPTION_ILLEGAL_INSTRUCTION:
	case EXCEPTION_INT_DIVIDE_BY_ZERO:
	case EXCEPTION_PRIV_INSTRUCTION:
	case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
	case EXCEPTION_STACK_OVERFLOW:
	case 0xC0000374: // heap corruption
	case 0xC0000409: // stack buffer overrun / fast fail
		break;
	default:
		return EXCEPTION_CONTINUE_SEARCH;
	}

	if (!IsOurDll(ep->ExceptionRecord->ExceptionAddress))
		return EXCEPTION_CONTINUE_SEARCH;

	if (InterlockedIncrement(&s_vehReports) > 3) // at most 3 reports per session
		return EXCEPTION_CONTINUE_SEARCH;

	RunCrashReport(ep, "vectored exception handler (first chance - the game may or may not have handled it)");
	return EXCEPTION_CONTINUE_SEARCH;
}

// ---- Path 3: abort() and std::terminate() ---------------------------------------------------
static void ReportSynthetic(const char *source)
{
	CONTEXT ctx;
	memset(&ctx, 0, sizeof(ctx));
	ctx.ContextFlags = CONTEXT_FULL;
	RtlCaptureContext(&ctx);

	EXCEPTION_RECORD er;
	memset(&er, 0, sizeof(er));
	er.ExceptionCode = CRASH_CODE_ABORT;
#ifdef _M_IX86
	er.ExceptionAddress = (PVOID)(ULONG_PTR)ctx.Eip;
#else
	er.ExceptionAddress = (PVOID)(ULONG_PTR)ctx.Rip;
#endif

	EXCEPTION_POINTERS ep;
	ep.ExceptionRecord = &er;
	ep.ContextRecord = &ctx;

	RunCrashReport(&ep, source);
}

static void __cdecl OnAbortSignal(int)
{
	ReportSynthetic("abort() (SIGABRT handler)");
}

static void __cdecl OnTerminate()
{
	ReportSynthetic("std::terminate() (uncaught C++ exception or noexcept violation)");
	abort();
}

// ===========================================================================
// Install / remove
// ===========================================================================
static bool CanWriteDir(const char *dir)
{
	char p[MAX_PATH];
	_snprintf(p, sizeof(p), "%s\\CrashHandler_Installed.txt", dir);
	p[sizeof(p) - 1] = 0;
	FILE *t = fopen(p, "w");
	if (!t)
		return false;
	fclose(t);
	return true;
}

void InstallCrashHandler(HMODULE hModule)
{
	s_hSelf = hModule;

	if (GetModuleFileNameA(hModule, s_dllPath, MAX_PATH))
	{
		strncpy(s_dllDir, s_dllPath, MAX_PATH);
		s_dllDir[MAX_PATH - 1] = 0;
		char *slash = strrchr(s_dllDir, '\\');
		if (slash)
			*slash = 0;
		else
			s_dllDir[0] = 0;
	}

	// Reports go next to the DLL if that folder is writable, otherwise to the temp folder
	s_outDir[0] = 0;
	if (s_dllDir[0] && CanWriteDir(s_dllDir))
	{
		strncpy(s_outDir, s_dllDir, MAX_PATH);
		s_outDir[MAX_PATH - 1] = 0;
	}
	else
	{
		char tmp[MAX_PATH];
		DWORD n = GetTempPathA(MAX_PATH, tmp);
		if (n > 0 && n < MAX_PATH)
		{
			if (tmp[n - 1] == '\\')
				tmp[n - 1] = 0;
			if (CanWriteDir(tmp))
			{
				strncpy(s_outDir, tmp, MAX_PATH);
				s_outDir[MAX_PATH - 1] = 0;
			}
		}
	}

	s_prevFilter = SetUnhandledExceptionFilter(CrashFilter);
	s_vehHandle = AddVectoredExceptionHandler(1, CrashVeh);
	signal(SIGABRT, OnAbortSignal);
	set_terminate(OnTerminate);

	// Marker file: proves the handler was installed by THIS build and shows where reports will go
	char markerPath[MAX_PATH];
	BuildPath(markerPath, sizeof(markerPath), "CrashHandler_Installed.txt");
	FILE *m = fopen(markerPath, "w");
	if (m)
	{
		time_t now = time(NULL);
		fprintf(m, "Crash handler installed %s", ctime(&now));
		fprintf(m, "Game DLL:             %s\n", s_dllPath);
		fprintf(m, "Reports are written to: %s\n", s_outDir[0] ? s_outDir : "(current directory)");
		fprintf(m, "Vectored handler:     %s\n", s_vehHandle ? "installed" : "FAILED");
		fprintf(m, "Previous filter:      %s\n", s_prevFilter ? "present (another handler was already installed)" : "none");
		fclose(m);
	}
}

void RemoveCrashHandler()
{
	if (s_vehHandle)
	{
		RemoveVectoredExceptionHandler(s_vehHandle);
		s_vehHandle = NULL;
	}
	SetUnhandledExceptionFilter(s_prevFilter);
}

// must be included after all other headers
#include "LintFree.h"