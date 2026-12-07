#include "sysconfig.h"
#include "sysdeps.h"

#include "autoconf.h"
#include "fsdb.h"
#include "options.h"
#include "serial.h"
#include "sleep.h"
#include "uae.h"
#include "xwin.h"
#include "clipboard.h"
#include "uae/fs.h"
#include "debug_win32.h"
#include "newcpu.h"
#include "debug.h"
#include "memory.h"
#include "inputdevice.h"
#include <stdio.h>
#include <sstream>
#include <string>

extern void cracker_joybutton(int joy, int button, int state);

static void cracker_debug_regs(char *out, int size)
{
    MakeSR();
    snprintf(out, size,
        "OK regs\nPC=%08X SR=%04X USP=%08X ISP=%08X\n"
        "D0=%08X D1=%08X D2=%08X D3=%08X\n"
        "D4=%08X D5=%08X D6=%08X D7=%08X\n"
        "A0=%08X A1=%08X A2=%08X A3=%08X\n"
        "A4=%08X A5=%08X A6=%08X A7=%08X\n",
        (unsigned)m68k_getpc(), (unsigned)regs.sr, (unsigned)regs.usp, (unsigned)regs.isp,
        (unsigned)regs.regs[0], (unsigned)regs.regs[1],
        (unsigned)regs.regs[2], (unsigned)regs.regs[3],
        (unsigned)regs.regs[4], (unsigned)regs.regs[5],
        (unsigned)regs.regs[6], (unsigned)regs.regs[7],
        (unsigned)regs.regs[8], (unsigned)regs.regs[9],
        (unsigned)regs.regs[10], (unsigned)regs.regs[11],
        (unsigned)regs.regs[12], (unsigned)regs.regs[13],
        (unsigned)regs.regs[14], (unsigned)regs.regs[15]);
}

static bool cracker_debug_state(std::istringstream& input, int& state)
{
    input >> std::ws;
    if (input.eof()) {
        state = 1;
        return true;
    }
    if (!(input >> state) || (state != 0 && state != 1)) return false;
    input >> std::ws;
    return input.eof();
}

// Only debug_tcp_poll/debug_tcp_loop call this, on the emulation thread.
// In particular, get_byte() and joystick state must not be accessed by TCP
// workers: hardware reads can run chipset timing code, not just fetch bytes.
extern "C" void cracker_uae_debug_io_execute(const char *request, char *out, int size)
{
#ifdef DEBUGGER
    static unsigned int held[2];
    static const char *const keys[] = { "up", "down", "left", "right", "fire0", "fire1" };
    static const char *const events[2][4] = {
        { "JOY1_UP", "JOY1_DOWN", "JOY1_LEFT", "JOY1_RIGHT" },
        { "JOY2_UP", "JOY2_DOWN", "JOY2_LEFT", "JOY2_RIGHT" },
    };
    auto apply = [&](int port, int index, int state) {
        if (index >= 4) {
            cracker_joybutton(port, index - 4, state);
            return true;
        }
        return inputdevice_uaelib(events[port][index], state ? "1" : "0") != 0;
    };
    std::istringstream input(request ? request : "");
    std::string command;
    input >> command;
    snprintf(out, size, "ERR invalid I/O command");
    if (command == "regs") {
        input >> std::ws;
        if (input.eof()) cracker_debug_regs(out, size);
    } else if (command == "mem") {
        unsigned int address;
        int length;
        if (!(input >> std::hex >> address >> std::dec >> length) || length <= 0) {
            snprintf(out, size, "ERR usage: mem <hexaddr> <len>");
            return;
        }
        input >> std::ws;
        if (!input.eof()) return;
        if (length > 256) length = 256;
        if (address > 0xffffffffu - (unsigned)(length - 1)) return;
        int pos = snprintf(out, size, "OK mem %08X %d\n", address, length);
        for (int i = 0; i < length && pos < size; i++) {
            if (!(i % 16)) pos += snprintf(out + pos, size - pos, "%08X:", address + i);
            pos += snprintf(out + pos, size - pos, " %02X", (unsigned)get_byte_debug(address + i) & 0xff);
            if (i % 16 == 15 || i == length - 1)
                pos += snprintf(out + pos, size - pos, "\n");
        }
    } else if (command == "joy") {
        int port, state = 1, index = -1;
        std::string action;
        if (!(input >> port >> action) || port < 0 || port > 1 || !cracker_debug_state(input, state)) {
            snprintf(out, size, "ERR usage: joy <0|1> <up|down|left|right|fire0|fire1> [0|1]");
            return;
        }
        for (int i = 0; i < 6; i++) if (action == keys[i]) index = i;
        if (index < 0 || !apply(port, index, state)) {
            snprintf(out, size, "ERR unknown joystick action: %s", action.c_str());
            return;
        }
        if (state) held[port] |= 1u << index;
        else held[port] &= ~(1u << index);
        snprintf(out, size, "OK joy %d %s %d", port, action.c_str(), state);
    } else if (command == "hold" || command == "unhold") {
        input >> std::ws;
        if (!input.eof()) return;
        int count = 0;
        for (int port = 0; port < 2; port++) {
            for (int index = 0; index < 6; index++) {
                if (!(held[port] & (1u << index))) continue;
                apply(port, index, command == "hold" ? 1 : 0);
                count++;
            }
            if (command == "unhold") held[port] = 0;
        }
        snprintf(out, size, "OK %s (%d)", command.c_str(), count);
    } else if (command == "key") {
        int state = 1;
        std::string name;
        if (!(input >> name) || !cracker_debug_state(input, state)) {
            snprintf(out, size, "ERR usage: key <KEY_xxx> [0|1]");
        } else if (name.compare(0, 4, "KEY_") != 0 ||
                   !inputdevice_uaelib(name.c_str(), state ? "1" : "0")) {
            snprintf(out, size, "ERR unknown key: %s", name.c_str());
        } else {
            snprintf(out, size, "OK key %s %d", name.c_str(), state);
        }
    }
#else
    snprintf(out, size, "ERR debugger support is not compiled in");
#endif
}

extern "C" int cracker_uae_debug_io(const char *request, char *out, int size)
{
#ifdef DEBUGGER
    return debug_tcp_io(request, out, size);
#else
    snprintf(out, size, "ERR debugger support is not compiled in\n");
    return -1;
#endif
}

extern "C" int cracker_uae_debug_command(const char *command, char *out, int size)
{
#ifdef DEBUGGER
    return debug_tcp_command(command, out, size);
#else
    snprintf(out, size, "ERR debugger support is not compiled in\n");
    return -1;
#endif
}

extern "C" void cracker_uae_debug_release(void)
{
#ifdef DEBUGGER
    debug_tcp_release();
#endif
}

// #include <fs/emu/hacks.h>

#ifndef PICASSO96
// just to make ncr_scsi compile. it will not work, of course,
// so do not try to use functions in ncr_scsi
uaecptr p96ram_start;
#endif

#ifdef WINDOWS
#else
// need to fake _timezone because some code from WinUAE depend on it (a
// Windows global variable)
int _timezone;
int _daylight;
#endif

// int pause_emulation = 0;
// int uaelib_debug = 0;

// int sleep_resolution = 1000 / 1;
// int pissoff_value = 15000 * CYCLE_UNIT;

//int uaeser_getdatalenght (void) {
//    return uaeser_getdatalength();
//}

void target_default_options (struct uae_prefs *p, int type) {
    //write_log("STUB: target_default_options p=%p type=%d\n", p, type);
    write_log("target_default_options p=%p type=%d\n", p, type);
    // FIXME: move out of here - into a (lib)amiga_ function
    write_log("target_default_options: enabling floppy sounds\n");

    // FIXME: Enabling floppy sounds by default...!
    for (int i = 0; i < 4; i++) {
        // p->floppyslots[i].dfxclick = 1;
        // FIXME: Relatively low volume (90 -> 100 - 90 = 10%)
        p->dfxclickvolume_disk[i] = 90;
        p->dfxclickvolume_empty[i] = 95;
    }

    if (type == 2 || type == 0) {
        // if this isn't set to -1, will caused problems for parallel
        // port joysticks
        p->host_samplersoundcard = -1;
    }

    p->host_rtgvblankrate = 0;
    p->host_midirouter = false;

#ifdef WORDS_BIGENDIAN
    p->picasso96_modeflags = 0x442;
#else
    p->picasso96_modeflags = 0x212;
#endif

    return;
}

int target_sleep_nanos(int nanos)
{
    struct timespec req;
    req.tv_sec = nanos / 1000000;
    req.tv_nsec = nanos % 1000000;
    // struct timespec rem
    nanosleep(&req, NULL);
    return 0;
}

static int sleep_millis2 (int ms, bool main)
{
    if (fsemu) {
        // printf("sleep_millis2 %d (main: %d)\n", ms, main);
    }

    /* FIXME: Check sleep_millis2 against od-win32/win32.cpp implementation. */
    // FIXME: HOW EXACT MUST THE SLEEP BE?
    //printf("sleep_millis %d\n", ms);
    // FIXME: check usage of this for CD32
    // usleep(ms * 1000);
    //uae_msleep(ms);
    struct timespec req;
    req.tv_sec = ms / 1000;
    req.tv_nsec = (ms % 1000) * 1000;
    // struct timespec rem
    nanosleep(&req, NULL);
    return 0;
}

int sleep_millis_main (int ms)
{
    if (fsemu) {
        //printf("sleep_millis_main %d\n", ms);
    }
	return sleep_millis2(ms, true);
}
int sleep_millis (int ms)
{
    if (fsemu) {
        // printf("sleep_millis %d\n", ms);
    }
	return sleep_millis2(ms, false);
}

int sleep_millis_amiga(int ms)
{
    if (fsemu) {
        printf("sleep_millis_amiga %d\n", ms);
    }
	int ret = sleep_millis_main(ms);
	return ret;
}

/* FIXME: change void *f to FILE* f */
void f_out(void *f, const TCHAR *format, ...)
{
    if (f == NULL) {
        return;
    }
    va_list arg_ptr;
    va_start(arg_ptr, format);
    vfprintf((FILE*) f, format, arg_ptr);
    va_end(arg_ptr);
}

int console_get_gui (TCHAR *out, int maxlen) {
    STUB("");
    return 0;
}

//#include "fsdb.h"
// FIXME: to fsdb_unix.cpp

int my_setcurrentdir (const TCHAR *curdir, TCHAR *oldcur)
{
    STUB("curdir=\"%s\" oldcur=\"%s\"", curdir, oldcur);
    return 0;
}

bool my_isfilehidden (const TCHAR *path)
{
    STUB("path=\"%s\"", path);
    return 0;
}

void my_setfilehidden (const TCHAR *path, bool hidden)
{
    STUB("path=\"%s\" hidden=%d", path, hidden);
}

int target_get_volume_name (
        struct uaedev_mount_info *mtinf,
        struct uaedev_config_info *ci, bool inserted, bool fullcheck, int cnt)
{
    /* FIXME: Check what target_get_volume_name in od-win32/win32_fileys.cpp
     * does. */
    STUB("");
    return 0;
}

// writelog
TCHAR* buf_out (TCHAR *buffer, int *bufsize, const TCHAR *format, ...) {
    if (buffer == NULL) {
        return 0;
    }
    va_list parms;
    va_start (parms, format);
    vsnprintf (buffer, (*bufsize) - 1, format, parms);
    va_end (parms);
    *bufsize -= _tcslen (buffer);
    return buffer + _tcslen (buffer);
}

void to_lower (TCHAR *s, int len) {
    for (int i = 0; i < len; i++) {
        s[i] = tolower(s[i]);
    }
}

void to_upper (TCHAR *s, int len) {
    for (int i = 0; i < len; i++) {
        s[i] = toupper(s[i]);
    }
}

TCHAR *target_expand_environment (const TCHAR *path, TCHAR *out, int maxlen)
{
	if (!path)
		return NULL;
	if (out == NULL) {
		return strdup(path);
	} else {
		_tcscpy(out, path);
		return out;
	}
}

#if 0
#include <signal.h>
#include "debug.h"
#ifdef __cplusplus_disabled
static RETSIGTYPE sigbrkhandler(...)
#else
static RETSIGTYPE sigbrkhandler (int foo)
#endif
{
#ifdef DEBUGGER
    activate_debugger ();
#endif

#if !defined(__unix) || defined(__NeXT__)
    signal (SIGINT, sigbrkhandler);
#endif
}
#endif

void setup_brkhandler (void)
{
    /*
#if defined(__unix) && !defined(__NeXT__)
    struct sigaction sa;
    sa.sa_handler = sigbrkhandler;
    sa.sa_flags = 0;
#ifdef SA_RESTART
    sa.sa_flags = SA_RESTART;
#endif
    sigemptyset (&sa.sa_mask);
    sigaction (SIGINT, &sa, NULL);
#else
    signal (SIGINT, sigbrkhandler);
#endif
    */
}

void sleep_cpu_wakeup(void)
{
    UAE_LOG_STUB_MAX(10, "");
}

void target_multipath_modified(struct uae_prefs *p)
{
    UAE_LOG_STUB("");
    /*
	if (p != &workprefs)
		return;
	memcpy(&currprefs.path_hardfile, &p->path_hardfile, sizeof(struct multipath));
	memcpy(&currprefs.path_floppy, &p->path_floppy, sizeof(struct multipath));
	memcpy(&currprefs.path_cd, &p->path_cd, sizeof(struct multipath));
	memcpy(&currprefs.path_rom, &p->path_rom, sizeof(struct multipath));
    */
}

void target_reset (void)
{
	clipboard_reset ();
}
