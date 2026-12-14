# Diagnostic and crash reports

Esc > Game > **Report a problem** (above Quit) > **Create a report** saves one
text file in `reports/` inside the game's folder and shows its whole path;
**Show the report file** opens its folder with the file selected (Explorer on
Windows; on Linux the file manager's `FileManager1.ShowItems`, else `xdg-open`
on the folder) to attach the file to the issue. Nothing is uploaded
automatically, and nothing is copied to the clipboard: the copy froze the Esc
menu on Linux (2026-12-14), so the file is the one way to share a report.

## Reason first (format 3, 2026-11-19)

Every report starts with three lines in plain words:

```text
Crash reason: Out of graphics memory (VRAM)
What to try: Lower the internal resolution (Graphics), set Performance > Memory use to Low ...
Error: FATAL: vmaCreateImage(...) failed: -2 (...)
```

The reason comes from the first processor exception, the log's last `FATAL:` or
`*** ` line, and the PC's free memory at the crash (runtime/diagnostics.c
`classify`). Kinds: out of graphics memory (VRAM: Vulkan -2, the texture
message), out of memory (RAM: Vulkan -1, "out of host memory", or a crash while
free memory was nearly gone), Vulkan device lost (-4), a missing game file
(`cannot open` / `cannot load` / `romfs:` / exefs messages), another Vulkan
error, an illegal instruction (CPU features, with the processor's AVX2 / FMA /
BMI2 / AVX / SSE4.2 listed), any other FATAL message (`Error: <message>`), a
crash in the graphics driver, stack overflow, heap corruption, abort, or a
crash with no error line.

## Crash dialog and the next start

Windows: the error dialog leads with the reason and the report's path, and has
**Show report file** (the dialog comes back after it, until Close). A
report is saved before the dialog opens, even if the player chooses Close.

Linux: the error box (no buttons: zenity can hang) shows the
reason and the report's path.

Both: the next start shows one page before the game, once: **The game closed
unexpectedly last time**, the reason, **Continue to the game**, **Show the
report file** and the report's whole path. Scripted runs
(`CTOAD_NO_CONFIG=1`, `--play`) skip it. The reports stay in the
`reports/` folder (the in-game menu doesn't list them).

Files are `report-<UTC>-<process>-<sequence>.txt` under `reports/` beside the
current file log. Without a file log, the game-data folder is used, or the
executable's folder before data initialization. `reports/.last-crash` (hidden)
remembers the last crash: the report's name, its reason, and `seen` once the
next start's card was shown. It used to be `last-crash.txt`, holding only the
report's name, and a player attached that instead of the report (#75); an
older `last-crash.txt` is still read, and removed at the next crash.

A session that ended without closing the game - the system's out-of-memory
killer, a power cut, a forced close - leaves no report of its own:
`reports/.session` (hidden; the process id and its log) is there while the game
runs and goes when it closes, restarts or reports a crash. Found at the next
start, it becomes a report from that session's log (by then rotated to
`CaptainToadRecomp.1.log`) and the next start's page, with the reason "No error
was recorded: the system may have ended the game ...".

## Forced crashes (tests)

`CTOAD_TEST_CRASH=<kind>` stops the game `CTOAD_TEST_CRASH_AFTER` seconds
(default 20) after start with the same error lines as the real crash: `vram`,
`ram`, `devlost`, `illegal` (a real illegal instruction), `fatal`, `segv`,
`ram-segv` (a real access violation with memory reported low,
`CTOAD_TEST_MEMORY_LOW`), `missing-file` (the RomFS image opened under a name
that isn't there, services/fs.c). `CTOAD_TEST_CRASH_DIALOG=show|close`
presses that dialog button without showing it (the dialog's text goes to the
log). The game only writes a report when it logs to a file, i.e. started without
a console (e.g. PowerShell `Start-Process`).

The report contains:

- App version and a cached FNV-1a executable fingerprint for distinguishing
  private builds sharing a version number (not a security verification hash).
- OS/platform, CPU name where available, logical processors and total RAM.
- Selected Vulkan GPU, driver name/information, raw driver version, device IDs
  and API version, cached while the device is healthy.
- Loaded game main build ID, first recorded host exception/address/PC/LR and
  the fault/backtrace/guest call chain already written to the log.
- Saved settings (up to 64 KiB), startup log (64 KiB for oversized logs) and
  most recent log entries (up to 1 MiB).
- The last session's log (`.1.log`, its start and its last 256 KiB) and the
  last shader preparation's logs (`cache/prepare.log`, `prepare-pipelines.log`:
  their start and their last 192 / 64 KiB).

Only the host executable is read for the startup fingerprint. Bundle contents
come from the settings and log, without collecting game assets, saves, a
directory archive or a process memory dump. The text can contain local paths
and mod names; review it before sharing. Terminal-only runs explicitly report
when no file log is available.

Fatal export is best-effort: memory/stack corruption, full or unwritable disks,
forced termination, or failures before logging/handlers initialize can prevent
capture. Original logging remains in place. Failed exports do not overwrite an
existing report. Missing GPU/game metadata is labeled unavailable rather than
queried from a failed device.

## Validation

Windows error-dialog and in-game buttons were exercised; the saved report was
inspected for actual CPU/GPU/driver/OS/game-build, settings and log. Quit
confirmation and exit were exercised. Native fixtures cover early startup and
missing settings, bounded logs retaining startup and crash tail, first-fault
preservation, unique files, small buffers, unavailable output directories,
rejecting an outside-folder marker, a known executable fingerprint, and recovery
in a new process after the old log is replaced.

Linux/macOS still need native builds and runtime tests. macOS has no new fatal
popup; its existing fatal/terminal behavior is retained and the in-game action
is available. Metal GPU metadata is not supplied by the Vulkan cache hook.

Fixtures require no game data. In an MSYS2 UCRT64 development shell:

```sh
mkdir -p build/report-tests
clang -O2 -Iruntime tools/test_diagnostics.c runtime/diagnostics.c -lSDL3 -o build/report-tests/check.exe
```

Run with a **new** directory as the first argument and mode `fault`, `early`,
or `capture` as the second. Mode `restart` reuses the directory from `capture`
to check cross-process preservation. Other modes refuse existing directories.
Mode `dialog` opens a labeled test popup; build that interactive fixture as a
GUI executable and launch normally so its dialog is visible. Never use
production folders for fixtures.
