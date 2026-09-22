#pragma once
#include <Arduino.h>

void devlog_init(void);
void devlog_printf(const char *fmt, ...);
String devlog_get_text(void);
void devlog_clear(void);
void devlog_load_from_storage(void);
void devlog_save_to_storage(void);

/* Runtime gate for serial output. The in-memory ring buffer is always
   filled (cheap); only Serial.println() is suppressed when disabled.
   Setting is persisted in NVS so it survives reboot. */
void devlog_set_enabled(bool enabled);
bool devlog_is_enabled(void);

/* Always-printed variant for boot banners, fatal errors, and the serial
   command parser itself. Bypasses the dev-mode gate but still fills the
   ring buffer. Use sparingly. */
void devlog_force_printf(const char *fmt, ...);

/* Feed a serial byte to the in-line command parser. Recognizes:
     +DEV ON     -> enable serial logging (persists in NVS)
     +DEV OFF    -> disable serial logging (persists in NVS)
     +DEV        -> print current status
   Call from the main loop while Serial.available() > 0. */
void devlog_serial_command_feed(int byte);
