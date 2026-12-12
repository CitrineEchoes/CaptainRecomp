// The app's version: the updater compares it with the newest release's tag (runtime/updater.c). Keep it the same as
// runtime/platform/windows.rc's FILEVERSION / ProductVersion (make dist checks).
#pragma once
#define APP_VERSION "1.0.0"

// Where updates come from: the GitHub repository ("owner/name") whose releases carry the Windows zip
// (make dist: "CaptainRecomp-<version>-windows.zip"). Empty: no update checks (the menu says so); a fork sets its own.
// CTOAD_UPDATE_REPO=<owner/name> overrides it (tests).
#define APP_UPDATE_REPO ""  // (CaptainRecomp: no releases to check - no network request at start)
