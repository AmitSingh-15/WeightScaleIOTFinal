#include "devlog.h"
#include <cstdarg>
#include <Preferences.h>

/* In-memory ring buffer for developer log display */
#define DEVLOG_BUF_SIZE 2048
static char s_log_buf[DEVLOG_BUF_SIZE];
static size_t s_log_len = 0;

/* Runtime gate. Default OFF — a fresh-flash device prints only the boot
   banner until the operator sends "+DEV ON" over serial. */
static bool s_devmode = false;

/* Persistent storage */
static const char *DEVLOG_NVS_NS  = "devlog";
static const char *DEVLOG_NVS_KEY = "enabled";

static void devlog_append_to_buffer(const char *line, size_t line_len)
{
    size_t needed = line_len + 1; /* +1 for '\n' */

    /* If buffer would overflow, discard oldest half */
    if (s_log_len + needed >= DEVLOG_BUF_SIZE - 1) {
        size_t half = s_log_len / 2;
        const char *cut = strchr(s_log_buf + half, '\n');
        if (cut) {
            cut++;
            size_t keep = s_log_len - (cut - s_log_buf);
            memmove(s_log_buf, cut, keep);
            s_log_len = keep;
        } else {
            s_log_buf[0] = '\0';
            s_log_len = 0;
        }
    }

    memcpy(s_log_buf + s_log_len, line, line_len);
    s_log_len += line_len;
    s_log_buf[s_log_len++] = '\n';
    s_log_buf[s_log_len] = '\0';
}

void devlog_init(void)
{
    s_log_buf[0] = '\0';
    s_log_len = 0;

    /* Load persisted dev-mode flag */
    Preferences prefs;
    prefs.begin(DEVLOG_NVS_NS, true);
    s_devmode = prefs.getBool(DEVLOG_NVS_KEY, false);
    prefs.end();

    /* Boot banner: always printed so a fresh device explains how to enable
       full logging without the user needing to read the source. */
    Serial.println();
    Serial.println("[DEVLOG] Initialized");
    Serial.print("[DEVLOG] Serial logging: ");
    Serial.println(s_devmode ? "ON" : "OFF (send '+DEV ON' to enable)");
}

void devlog_set_enabled(bool enabled)
{
    if (s_devmode == enabled) return;
    s_devmode = enabled;

    Preferences prefs;
    prefs.begin(DEVLOG_NVS_NS, false);
    prefs.putBool(DEVLOG_NVS_KEY, enabled);
    prefs.end();

    /* Force-print the transition so the operator sees it regardless of state. */
    Serial.print("[DEVLOG] Serial logging now ");
    Serial.println(enabled ? "ON" : "OFF");
}

bool devlog_is_enabled(void)
{
    return s_devmode;
}

void devlog_printf(const char *fmt, ...)
{
    /* Fast-path: when dev mode is off, skip vsnprintf entirely AND skip
       the ring-buffer append. The ring buffer is only useful when someone
       is going to read it (dev UI / +DEV ON window), so suppressing it
       here drops the cost of all callers to a single branch. */
    if (!s_devmode) return;

    va_list args;
    va_start(args, fmt);

    char line[160];
    int n = vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    if (n < 0) return;

    Serial.println(line);

    size_t line_len = strlen(line);
    devlog_append_to_buffer(line, line_len);
}

void devlog_force_printf(const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);

    char line[160];
    int n = vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    if (n < 0) return;

    Serial.println(line);

    size_t line_len = strlen(line);
    devlog_append_to_buffer(line, line_len);
}

/* ===== Inline serial command parser =====
   Recognises a leading "+DEV" followed by optional ON/OFF. The parser is
   line-oriented (CR or LF terminates a command) and tolerant of trailing
   whitespace. */
void devlog_serial_command_feed(int byte)
{
    static char  cmd_buf[24];
    static size_t cmd_len = 0;

    /* End of line: terminate, parse, reset. */
    if (byte == '\n' || byte == '\r') {
        if (cmd_len == 0) return;
        cmd_buf[cmd_len] = '\0';

        /* Trim trailing whitespace. */
        while (cmd_len > 0 && (cmd_buf[cmd_len - 1] == ' ' || cmd_buf[cmd_len - 1] == '\t')) {
            cmd_buf[--cmd_len] = '\0';
        }

        /* Case-insensitive prefix match on "+DEV". */
        if (cmd_len >= 4 &&
            (cmd_buf[0] == '+') &&
            (cmd_buf[1] == 'D' || cmd_buf[1] == 'd') &&
            (cmd_buf[2] == 'E' || cmd_buf[2] == 'e') &&
            (cmd_buf[3] == 'V' || cmd_buf[3] == 'v'))
        {
            /* Skip "+DEV" and any whitespace */
            size_t i = 4;
            while (i < cmd_len && (cmd_buf[i] == ' ' || cmd_buf[i] == '\t')) i++;

            if (i >= cmd_len) {
                /* Bare "+DEV" → status */
                Serial.print("[DEVLOG] Status: ");
                Serial.println(s_devmode ? "ON" : "OFF");
            } else if (strcasecmp(cmd_buf + i, "ON") == 0) {
                devlog_set_enabled(true);
            } else if (strcasecmp(cmd_buf + i, "OFF") == 0) {
                devlog_set_enabled(false);
            } else {
                Serial.print("[DEVLOG] Unknown arg: ");
                Serial.println(cmd_buf + i);
                Serial.println("[DEVLOG] Usage: +DEV [ON|OFF]");
            }
        }
        /* (Silently ignore non-"+DEV" lines — keeps the parser invisible
           to anyone pasting other text into the terminal.) */

        cmd_len = 0;
        return;
    }

    /* Accumulate, with overflow guard. */
    if (cmd_len < sizeof(cmd_buf) - 1) {
        cmd_buf[cmd_len++] = (char)byte;
    } else {
        /* Overflow → reset buffer, drop the line. */
        cmd_len = 0;
    }
}

String devlog_get_text(void)
{
    if (s_log_len == 0) return String("(no logs)");
    return String(s_log_buf);
}

void devlog_clear(void)
{
    s_log_buf[0] = '\0';
    s_log_len = 0;
}

void devlog_load_from_storage(void)
{
}

void devlog_save_to_storage(void)
{
}
