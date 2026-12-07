#pragma once

// Installs an unhandled-exception filter that writes CrashLog.txt and a
// CrashDump_<timestamp>.dmp next to the DLL when the game crashes.
void InstallCrashHandler(HMODULE hModule);
void RemoveCrashHandler();

// ---------------------------------------------------------------------------
// Breadcrumbs: a tiny ring buffer of "what the game was doing" notes.
// The newest ones are printed in CrashLog.txt, so you can see what was being
// processed right before the crash (which player / unit / city, etc.).
//
//   'what' MUST be a string literal (only the pointer is stored, nothing is copied)
//   a, b, c are optional IDs (player, unit, city, plot index ...); -1 = unused
//
// Example:  CRASH_CRUMB("CvUnit::doTurn", getOwner(), GetID(), -1);
// Cost is a few instructions, but don't put it inside very hot inner loops.
// ---------------------------------------------------------------------------
void CrashBreadcrumb(const char *where, const char *what, int a = -1, int b = -1, int c = -1);

#define CRASH_CRUMB(...) CrashBreadcrumb(__FUNCTION__, __VA_ARGS__)