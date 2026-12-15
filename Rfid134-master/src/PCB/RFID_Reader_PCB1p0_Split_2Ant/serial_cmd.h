#pragma once

#include <Arduino.h>

void processSerialCommand(const String& command);

// 1.5.1: a USB command received during the Idle Mode USB recovery window turns
// Dashboard Mode on, so the reader stays reachable after the window ends.
void maybeEnableDashboardModeFromUsbWindow(const String& command);
