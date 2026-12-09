#pragma once
// Wake word mode: armed while the Big Red Button lid is shut.
// Saying the wake phrase starts the normal mic recording + STT path.

#include <functional>
#include <string>

struct AppConfig;

// notify(message, recording_now): print a line the same way the button path does.
using WakeNotify = std::function<void(const std::string&, bool)>;

void wakeStart(AppConfig& config, WakeNotify notify);
void wakeStop();
// Called by the HID loop on every case state change.
void wakeSetArmed(bool armed);
bool wakeEnabled();     // config says wake_enabled
bool wakeAvailable();   // detector loaded OK
bool wakeFailed();      // detector failed to load (button only)
bool wakeArmed();
// Must be called before anything else opens the mic. Stops the wake capture
// and waits for arecord to exit so the device is free.
void wakeReleaseMic();
