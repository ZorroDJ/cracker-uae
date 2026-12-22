# CRACKER-UAE (fù FS-UAE) by ZorroDJ

Hi Guys, welcome to this fork of FS-UAE, with some addictions for the **modern & brave Amiga cracker**, optimized for Linux:

## Flexi-debugger ##

### Local TCP command interface ###
- Opt-in server bound to 127.0.0.1, with a configurable port.
- Enabled through --debug_server=1 --debug_server_port=23456, or equivalent environment variables.
- `--debug_server_port=0` takes an ephemeral port, logged in the "Debug server listening" line.
- Line-based protocol with OK/ERR replies and a . response terminator.
- The greeting has its own `.` terminator. Consume it before sending commands,
  then read each complete reply through its terminator. Payload lines beginning
  with `.` are dot-stuffed; remove one leading dot when decoding them.

### Defaults ###
- Floppies are **write-protected by default** on all four drives. Make a drive
  writable with the GUI checkbox, `floppyNwp=false`, or
  `floppy protect <drive> off`.
- DF0 **floppy sound is on by default** (external A500 set). The samples are in
  the repository under `floppysounds/`; copy them to `~/FS-UAE/Floppy sounds/`.
- The A500 starts with **Kickstart 1.2 · 512 KB**; variants add 1.2 with the
  512 KB slow memory and the classic 1.3 with slow memory.

### Instance lock ###
Normal runs keep the single-instance lock. Debug runs lock by port instead, so sessions on different ports (and sessions with `--debug_server_port=0`) can run together, and no message box is shown:
- `--instance-lock=app|port|none|name` (default: `app`, or `port`/`none` with the debug server).
- `--instance-name=NAME` for `--instance-lock=name`.
- `--instance-wait=SECONDS` polls instead of failing at once.
- `--replace-existing` SIGTERMs the holder (SIGKILL after 5 s), for an orphaned AI session.
- `--no-message-box` never shows the lock/error message boxes.
Lock failures return 2 (in use) or 3 (wait timeout) and are also logged.

- Python client: tools/cracker-uae-debug.py.
  Example: `python3 tools/cracker-uae-debug.py --port 23456 frames`.

### Remote commands ###
- ping, help, frames
- regs — coherent CPU register snapshot, including the current instruction PC
- mem <hex-address> <length> — guest memory hex dump (length is decimal, capped at 256 bytes)
- joy <0|1> <up|down|left|right|fire0|fire1> [0|1] — hold/release an emulated
  joystick input; port 0 is the first Amiga port (`JOY1_*` input events),
  port 1 is the second, usual joystick port (`JOY2_*` input events).
  Omitted state means 1 (pressed); send state 0 to release.
- hold / unhold — reapply / release inputs held through `joy`
- key <KEY_xxx> [0|1] — press/release a named Amiga key, e.g. `KEY_SPACE`,
  `KEY_RETURN`, or `KEY_A`. Unknown keys and invalid states return `ERR`.
- floppy [<drive 0-3>] <path|name> - insert an image; a readable path is
  used directly, a bare name is resolved in ~/FS-UAE/Floppies/ (or
  $CRACKER_UAE_FLOPPY_DIR) trying .adf/.adz/.dms/.ipf
- floppy status - show the image in each drive, with [ro] or [rw]
- floppy protect <drive 0-3> on|off - write-protect or make writable a drive
- floppies - list the image library
- floppy logtrack on|off - log the loaded image geometry (size, tracks, sectors, ddhd)
- floppysound on|off [set] - enable/disable DF0 floppy sound with an external
  sample set (A500, A500Real, LOUD, ST); samples go in ~/FS-UAE/Floppy sounds/
- eject <drive 0-3> - eject the media from a drive
- libtrace config|output|task|enable <value> - libtrace control
- reset, quit
- screenshot [path] - capture the emulator’s post-planar-conversion RGB framebuffer, directly to PNG.
We also fixed screenshot handling to respect the framebuffer’s actual row stride, eliminating distorted captures.
- the original debugger interface can be invoked in that way (enjoy a bit of italian!):
```
debug h          → help originale dei comandi disponibili
debug T          → task list
debug K          → stato libtrace
debug t          → single-step
debug f ADDRESS  → breakpoint
debug g          → riprende l’esecuzione
debug x          → esce dal debugger e riprende
debug status     → stato running/halted, senza interrompere
debug detach     → rilascia il controllo remoto
```

### Emulation-thread I/O and input automation ###

`regs`, `mem`, `joy`, `key`, `hold`, and `unhold` are serialized on the
emulation thread. They work while the CPU is running or stopped and preserve
its state: input commands do **not** resume a breakpoint or debugger pause.
Use `debug g` explicitly to continue. Memory-mapped hardware reads therefore
run on the emulation thread too; they can still have the hardware's normal
read side effects.

Held inputs persist across client connections. Release a joystick input with
state `0` or use `unhold` for all joystick inputs held by the server. Release
keyboard keys separately, for example `key KEY_SPACE 0`. These commands inject
emulated input; they do not replace the keyboard handler of a guest game.

For example, `joy 1 up 1` holds UP on the second port, `joy 1 fire0 1` presses
FIRE, and `joy 1 fire0 0` releases FIRE while leaving UP held. The caller
chooses the hold duration. When diagnosing a breakpoint, these commands can
change the input state while keeping the CPU stopped until `debug g`.

### Debugger regression checks ###

Live I/O regression (run against a fresh instance with the debug server enabled):
`python3 tools/test_debug_server_io.py --port 23456`. This checks both joystick
ports against CIA/JOYDAT, command validation, paused-PC preservation, and
continued frame progress during repeated running hardware reads.
The protocol client can also be checked without an emulator:
`python3 tools/test_debug_server_protocol.py` (fragmented greeting/replies,
long output, dot-stuffing, errors, and truncated connections).

### Extended floppy tracks ###

Back in the days, it was common, when fast-releasing (ex. 0day WAREZ), to just add one track to disk (81), put here a bit of demo/trainer/crack, the go back to the original chain of load. I still have some disks of this type, but no *UAE emulator supports it. Until now.

ADF and DMS images with up to 84 cylinders (tracks 0-83, 924 KiB DD)
are supported. The DMS decoder unpacks data tracks 0..83; track 80 is
still FILEID.DIZ only when small. `floppy logtrack on` shows the geometry
(84 cylinders load as tracks=168, 11 sectors).

## IPF support (native libipf, 100% open-source!) ##

Full read/write support for Interchangeable Preservation Format disk images, via a
**native, stand-alone decoder** (`libipf/`, no external CAPS library required):

- Pure decoding engine written from the published IPF format specification: ring-buffer
  track encoding, forward/backward gap streams, density decoding (CopyLock/Speedlock/ABA
  families), MFM fixup and overlap/splice computation.
- Writes never touch the image: a side-car `.delta` file beside the `.ipf` stores the
  modified tracks (delete it to get the pristine image back).
- Bonus: a complete native WD1772-style FDC emulator with IRQ/DRQ (`ipf_fdc_*`).
- Validated bit-perfect against a reference loader on **481 images / 79,327 tracks**
  (1987-1990) — 99.89% of non-fuzzy tracks byte-identical, weak/fuzzy handling included;
  spot-checks on random subsets reach 100%.
- In-emulator A/B: rebuild with the optional reference backend (`IPF_BACKEND=vendor`) and
  flip backends at runtime to diff behaviors on the same machine.

Insert an IPF the usual way (`floppy0 = /path/game.ipf` in the config; `floppy <path>` from
the debug server works too). See [libipf/README.md](libipf/README.md) for the full API and
verification numbers.

## Libtrace++ (Libtrace port to FS-UAE 5) ##
[libtrace](https://lallafa.de/blog/2016/09/libtrace-a-library-function-tracer-for-fs-uae/) by lallafa with fixes & extensions. Now you can easily trace also BCPL system calls from Kickstart 1.x (backend LVO non-JMP and BCPL calls profiles)! **Please don't enable JIT for best results!**, es: set CRACKER_UAE_LIBTRACE=1 on shell, like:
```
libtrace config /path/to/profile.cfg
libtrace output /path/to/calls.log
libtrace task Initial CLI
libtrace enable 1
reset
```

### Original features ###
- Ported the original libtrace and FD metadata parser.
- Fixed resident activation by lowering its priority below Expansion.
- Debugger commands: K, Ke, Kc, Kt, Ko; K replaces the original L prefix because L already means “load memory.”
###  TCP controls: ###
libtrace config <path>
libtrace output <path>
libtrace task <name>
libtrace enable <0|1>
- Configuration changes are queued on the emulation thread; installation occurs on reset.
###  DOS 1.x and native BCPL tracing ###
- Added a read-only instruction observer for non-JMP DOS library vectors.
- Added native BCPL SAVE/RET observation using the live global vector and BCPL frame.
- Captures public DOS results in D0, native BCPL results in D1, and bounded, escaped BSTR previews.
- Initial BCPL signatures: writes, writef, wrch, writen, newline, rdch, readn, input, output.
###  Validation ###
- Added tools/libtrace-smoke.py for tracing, filtering, reset and re-enable tests.
- Verified on Workbench 1.2 / Kickstart 1.3, including the original BCPL Echo and a mixed C/BCPL probe.
- The new instruction-observer backend currently supports the 68000 interpreter without JIT.

# WHY

1) Because it's fun
2) To make a world-first: writing a [VBCC](http://www.compilers.de/vbcc.html) backed to skip C runtime and use BCPL from C in Kickstart 1.x to make CLI commands smaller
3) To trace/investigate/crack anything with ease

Check [od-fs/README.md](od-fs/README.md) for plain old FS-UAE README file.

# WHOAMI

You know who I'm. I'm a fine software engineer from Italy, you know.

---

## Upstream FS-UAE / WinUAE

See [od-fs/README.md](od-fs/README.md) for the full FS-UAE README file.

The FS-UAE repository is now a superset of the [WinUAE](https://github.com/tonioni/WinUAE) repository. This makes it easier to merge/compare code, and also build both FS-UAE and WinUAE test builds from the same shared code base.

This program is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation; either version 2 of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License along with this program; if not, see [https://www.gnu.org/licenses/](https://www.gnu.org/licenses/).

<!--
Original README.md FROM WinUAE follows, kept, to make code merges easier.

Optional GDB debugging is described in
[the shared debugging guide](README_unix.md#gdb-debugging).

1) Requirements: Windows 7 32-bit/64-bit or newer.

2) Visual Studio 2017 Community with the following feature:
	"Desktop Development with C++" with follow option:
	-"Support Windows XP for C++"
	-"Windows 8.1 SDK UCRT SDK"
	-"Windows 10 SDK 10.0.17763.0"

3) Download and Install the Windows Driver Kit (WDK). 16299 (1709) or newer.
		
	Download Link -> https://docs.microsoft.com/en-us/windows-hardware/drivers/other-wdk-downloads
	
4) Download the zip packages include and lib "winuaeinclibs.zip" and create the directory "c:\dev" and extract all. When finished you have "c:\dev\include" and \"c:\dev\lib" 
	 	 
	Download Link -> https://download.abime.net/winuae/files/b/winuaeinclibs.zip
		
5) Download WinUAE source packages and extract all (anywhere you want).

	Download Link -> https://github.com/tonioni/WinUAE/archive/<version>.zip
	or (preferably) use git client.

6) Download the zip package aros.rom.cpp.zip and extract into WinUAE source directory.

	Download Link -> https://download.abime.net/winuae/files/b/aros.rom.cpp.zip	
				
7) Download and Install Nasm (Assembler Compiler) and put it in PATH

	https://www.nasm.us/

8) In Visual Studio click on "File"->"Open"->"Project/Solution" select the folder <source directory>\od-win32\winuae_msvc15\winuae_msvc.sln (Ignore error message "Unsupported" and click ok)

9) In The solution 'winuae_msvc' you can unload or delete the following projects (and all others not needed in step 12):
	-uaeunp
	-consolewrapper
	-decompess
	-fdrawcmd
	-ipctester
	-resourcedll
	-singlefilehelper
	-wix

10) Change to 32-bit Release mode.

11) Build following projects in following order:
	build68k
	genlinetoscr
	genblitter
	gencpu
	gencomp
	prowizard
	unpackers
		
12) Switch to Test (debug build) or FullRelease (full optimized) and select either 32-bit or 64-bit. Compile.

Finished. In "D:\Amiga\" you find winuae.exe and winuae64.exe
-->
