/*
 * Implant RFID Reader - ESP32-S3 Firmware
 * ================================================================================
 *
 * PROPRIETARY SOFTWARE
 * Copyright (c) 2025 Establishment Labs
 * Developed by Little Endian Engineering
 *
 * Version: 1.5.1 (Light Sleep + Multi-Button + BLE + Idle Mode USB Service Access)
 * Date: July 2026
 *
 * Includes Dashboard Mode service access, configurable low-SoC idle entry,
 * low-SoC USB recovery window, idle event logging, battery calibration, and
 * dual-antenna RFID read support.
 */

#include <SPIFFS.h>
#include <esp_system.h>

#include "types.h"
#include "pins.h"
#include "globals.h"
#include "config.h"
#include "led_status.h"
#include "rtc_time.h"
#include "flash_store.h"
#include "ble_comm.h"
#include "rfid_reader.h"
#include "sleep_wake.h"
#include "button.h"
#include "serial_cmd.h"

void setup() {
  // ESP32-S3: Working boot pattern (from successful LED test)
  delay(300);                       // Allow time for USB to settle
  Serial.begin(115200);             // USB-CDC
  
  // Give macOS time to enumerate CDC and IDE time to reopen port
  unsigned long t0 = millis();
  while (!Serial && millis() - t0 < 2000) {}  // Wait a bit for connection

  // Print reset reason immediately to diagnose connection resets
  esp_reset_reason_t reset_reason = esp_reset_reason();
  const char* reset_reason_str = "";
  switch (reset_reason) {
    case ESP_RST_POWERON: reset_reason_str = "POWERON"; break;
    case ESP_RST_EXT: reset_reason_str = "EXT (external pin)"; break;
    case ESP_RST_SW: reset_reason_str = "SW (software)"; break;
    case ESP_RST_PANIC: reset_reason_str = "PANIC (exception)"; break;
    case ESP_RST_INT_WDT: reset_reason_str = "INT_WDT (interrupt watchdog)"; break;
    case ESP_RST_TASK_WDT: reset_reason_str = "TASK_WDT (task watchdog)"; break;
    case ESP_RST_WDT: reset_reason_str = "WDT (watchdog)"; break;
    case ESP_RST_DEEPSLEEP: reset_reason_str = "DEEPSLEEP"; break;
    case ESP_RST_BROWNOUT: reset_reason_str = "BROWNOUT"; break;
    case ESP_RST_SDIO: reset_reason_str = "SDIO"; break;
    case ESP_RST_USB: reset_reason_str = "USB (USB-CDC reset)"; break;
    default: reset_reason_str = "UNKNOWN"; break;
  }
  Serial.printf("[BOOT] Reset reason: %d (%s)\n", (int)reset_reason, reset_reason_str);
  Serial.flush();

  Serial.println("Start");
  Serial.println("[BOOT] ESP32-S3 RFID Reader starting...");
  delay(500);  // Give time to see this message
  
  Serial.println("[BOOT] Initializing SPIFFS...");
  SPIFFS.begin(true);
  Serial.println("[BOOT] SPIFFS initialized");

  // Initialize RGB LED pins (ESP32-S3: Using safe GPIO pins)
  Serial.println("[BOOT] Setting up LEDs...");
  pinMode(LED_RED_PIN, OUTPUT);
  pinMode(LED_GREEN_PIN, OUTPUT);
  pinMode(LED_BLUE_PIN, OUTPUT);
  setLEDStatus("booting");  // Set booting status (white)
  Serial.println("[BOOT] LEDs configured");
  
  // ESP32-S3: Flash LED to show we're alive (like working test)
  for(int i = 0; i < 3; i++) {
    setLEDColor(1, 1, 1);  // White
    delay(200);
    setLEDColor(0, 0, 0);  // Off
    delay(200);
  }
  // Restore booting status after LED test
  setLEDStatus("booting");  // Keep white during boot process
  Serial.println("[BOOT] LED test completed");

  Serial.println("[BOOT] Loading configuration...");
  if (configExists()) loadConfig();
  Serial.println("[BOOT] Configuration loaded");
  
  // Restore Dashboard Mode if it was active before reset
  // This prevents connection drop after reset on macOS
  if (dashboardModeActive) {
    Serial.println("[BOOT] Restoring Dashboard Mode (was active before reset)");
    Serial.println("[DASHBOARD] *** DASHBOARD MODE RESTORED (Persistent) ***");
    Serial.println("[DASHBOARD] ESP32 will stay awake - no periodic reads");
    Serial.println("[DASHBOARD] BLE advertising started for mobile app connectivity");
    Serial.println("[DASHBOARD] LED update deferred until boot completes");
    startBLEAdvertising();  // Start BLE advertising for mobile apps
    Serial.printf("[DASHBOARD] Verification: dashboardModeActive=%s, LED status=%s\n",
                  dashboardModeActive ? "true" : "false", currentLEDStatus.c_str());
  } else {
    Serial.println("[BOOT] Dashboard Mode was NOT active before reset (normal sleep mode)");
  }

  Serial.println("[BOOT] Initializing RTC...");
  initRTC();
  rtcIdleLatch = !rtcAvailable;
  evaluateIdleState();
  Serial.println("[BOOT] RTC initialized");
  
  Serial.println("[BOOT] Initializing Flash...");
  initFlash();
  Serial.println("[BOOT] Flash initialized");

  Serial.println("[BOOT] Setting up RFID...");
  startTime = millis();
  Serial1.begin(9600, SERIAL_8N2, RFID_TX_PIN);
  rfid.begin();
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  pinMode(RFID_PWR_PIN, OUTPUT); // Initialize RFID Module
  // ANT1 default path: ANT_SEL pin in HiZ (input, no drive)
  pinMode(ANT_SEL_PIN, INPUT);
  initSocSensor();
  Serial.println("[BOOT] RFID initialized");
  printBatterySoc("Boot init");
  evaluateIdleState();

  Serial.println("[BOOT] Checking stored readings...");
  // concise summary instead of dumping all readings
  if (readingCount > 0) {
    printReadingsSummary();
  } else {
    Serial.println("[FS] No readings stored yet.");
  }

  // Initialize periodic scheduler to "now"
  lastPeriodicRead = millis();
  Serial.println("[BOOT] Periodic scheduler initialized");

  // UART wake-up threshold will be set in configureWakeSources() when needed

  Serial.println("[BOOT] Initializing button state...");
  // Initialize button state
  lastButtonState = digitalRead(BUTTON_PIN);
  buttonPressed = false;
  longPressDetected = false;
  longPressFeedbackStarted = false;
  Serial.println("[BOOT] Button state initialized");

  Serial.println("[BOOT] Ready (Light Sleep mode)");
  Serial.println("[BOOT] Periodic reads will be skipped when Dashboard Mode is ON");
  Serial.println("[BOOT] BLE advertising enabled only during Dashboard Mode");
  Serial.printf("[BOOT] Multi-Button: Short press=RFID read, Long press (%lums)=Toggle Dashboard Mode\n", longPressMs);
  
  // ESP32-S3: Setup complete
  Serial.println("[BOOT] Setup complete");
  Serial.println("[BOOT] ESP32-S3 RFID Reader ready - USB connection stable");
  
  // Set LED status AFTER all boot messages are complete.
  // Priority: idle > dashboard > sleeping.
  if (idleModeActive) {
    setLEDStatus("idle");  // Yellow LED for idle mode
    storeIdleEvent(latestIdleReason);
    Serial.printf("[IDLE] Active at boot (%s)\n", idleReasonToString(latestIdleReason));
  } else if (dashboardModeActive) {
    setLEDStatus("dashboard_active");  // Red LED for dashboard mode
  } else {
    setLEDStatus("sleeping");  // Blue LED for normal sleep mode
  }
  
  if (verbose) Serial.println(); // Blank line after boot completion
  Serial.flush();  // Ensure all messages are sent
}

void loop() {
  // ESP32-S3: Simple yield for task management (following working test pattern)
  yield();

  // Evaluate idle state every loop to catch SoC transitions at runtime
  static bool prevIdleModeActive = false;
  static IdleReason prevIdleReason = IDLE_NONE;
  static bool idleTransitionInitialized = false;
  evaluateIdleState();
  if (!idleTransitionInitialized) {
    prevIdleModeActive = idleModeActive;
    prevIdleReason = latestIdleReason;
    idleTransitionInitialized = true;
  }
  if (idleModeActive != prevIdleModeActive || latestIdleReason != prevIdleReason) {
    if (idleModeActive) {
      VERBOSE_PRINTF("[IDLE] ENTER (%s)\n", idleReasonToString(latestIdleReason));
      storeIdleEvent(latestIdleReason);
      setLEDStatus("idle");
    } else {
      VERBOSE_PRINTLN("[IDLE] EXIT");
      setLEDStatus(dashboardModeActive ? "dashboard_active" : "sleeping");
    }
    prevIdleModeActive = idleModeActive;
    prevIdleReason = latestIdleReason;
  }
  
  // ============================================================================
  // PRIORITY: Serial command processing when dashboard access is allowed
  // ============================================================================
  // Dashboard access is allowed in Dashboard Mode and during the low-SoC USB
  // recovery window, so the dashboard can connect before the device sleeps again.
  if (dashboardAccessAllowed() && Serial.available()) {
    String command = Serial.readStringUntil('\n');
    command.trim();
    
    // Skip empty commands
    if (command.length() > 0) {
      VERBOSE_PRINTF("[SERDBG] LOOP_RX_FASTPATH t=%lu cmd='%s'\n", millis(), command.c_str());
      // Mark host as active for sleep gating
      lastCommandTime = millis();
      
      // Immediately respond to any command to prevent sleep during processing
      Serial.println("CMD_RECEIVED");
      Serial.flush();

      // 1.5.1: keep the Dashboard connected after the Idle Mode USB window ends.
      maybeEnableDashboardModeFromUsbWindow(command);
      
      // Process command using the same handler as the main Serial section
      // This ensures consistent behavior whether Dashboard Mode is active or not
      processSerialCommand(command);
      
      // After processing command, return to loop start to check for more commands
      // This ensures Serial commands are processed with highest priority while
      // dashboard access is allowed.
      return;
    }
  }
  
  // ----- Handle UART wake-up first (highest priority) -----
  if (uartWakePending) {
    uartWakePending = false;
    VERBOSE_PRINTLN("[UART] Wake-up detected - staying awake for command processing");
    VERBOSE_PRINTLN("[UART] *** UART WAKE-UP WORKING ***");
    
    // UART wake-up occurred. Process any pending command without implicitly
    // changing Dashboard Mode; Dashboard Mode changes only by explicit command
    // or configured long button press.
    
    // Mark host as active to prevent immediate re-sleep
    lastCommandTime = millis();
    VERBOSE_PRINTF("[UART] lastCommandTime set to: %lu\n", lastCommandTime);
    
    // Wait longer for command to arrive (dashboard needs more time to send)
    VERBOSE_PRINTLN("[UART] Waiting for command...");
    delay(1000); // Increased delay to give dashboard more time
    
    // Process any pending serial commands immediately (like button does with RFID)
    if (Serial.available()) {
      String command = Serial.readStringUntil('\n');
      command.trim();
      
      // Skip empty commands
      if (command.length() > 0) {
        // Process the command immediately (same logic as in main serial section)
        Serial.println("CMD_RECEIVED");
        Serial.flush();
        
        // Process command using centralized function for consistency
        // This handles all commands including dashboard mode, status, debug, get/set, etc.
        processSerialCommand(command);
        
        // Exit immediately after processing to return to loop start
        return;
      }
    } else {
      // No immediate command available, but stay awake for a bit to allow command to arrive
      VERBOSE_PRINTLN("[UART] No immediate command - staying awake for command arrival");
      // The lastCommandTime is already set, so we'll stay awake
    }
    
    // CRITICAL: After UART wake-up, skip all other processing and return to main loop
    // This prevents timer wake-up from interfering with UART command processing
    return;
  }

  // ----- Handle GPIO wake as a virtual press (covers short/early releases) -----
  if (buttonWakePending) {
    buttonWakePending = false;
    VERBOSE_PRINTF("[BTNDBG] GPIO_WAKE_START t=%lu btn_state=%d\n", millis(), digitalRead(BUTTON_PIN) == LOW ? 1 : 0);

    // GPIO wake-up means button was pressed while sleeping
    // Check current button state first - if already released, it was a quick press
    bool buttonCurrentlyPressed = (digitalRead(BUTTON_PIN) == LOW);
    unsigned long pressStartTime = millis();
    
    if (buttonCurrentlyPressed) {
      // Button is still pressed - wait for release and measure duration
      while (digitalRead(BUTTON_PIN) == LOW) {
        delay(10);
        // Check for long press feedback while waiting
        unsigned long currentTime = millis();
        unsigned long pressDuration = currentTime - pressStartTime;
        
        // Start feedback at 1 second
        if (pressDuration >= LONG_PRESS_FEEDBACK_MS && !longPressFeedbackStarted) {
          longPressFeedbackStarted = true;
          // Long-press feedback state is tracked without additional serial output.
        }
        
        // Detect long press completion
        if (pressDuration >= longPressMs && !longPressDetected) {
          longPressDetected = true;
          VERBOSE_PRINTLN("[BUTTON] *** LONG PRESS DETECTED ***");
          VERBOSE_PRINTLN("[BUTTON] Release button to toggle dashboard mode");
        }
      }
    } else {
      // Button already released - it was a quick press that woke us up
      // Give it a minimum duration to ensure it's treated as a valid press
      // This handles the case where button was pressed and released before we could measure
      VERBOSE_PRINTLN("[BUTTON] GPIO wake -> Quick press detected (already released)");
      delay(50); // Small delay to ensure button state is stable
    }
    
    // Measure total duration (or use minimum for quick presses)
    unsigned long totalDuration = millis() - pressStartTime;
    
    // For quick presses that were already released, ensure minimum duration
    if (!buttonCurrentlyPressed && totalDuration < 50) {
      totalDuration = 50; // Treat as valid short press
    }
    
    if (totalDuration < longPressMs) {
      // Short press - trigger RFID read
      // Use adaptive debounce: 50ms when awake, 50ms minimum for wake-up presses
      unsigned long minPressTime = 50; // Reduced threshold for wake-up presses
      
      if (totalDuration >= minPressTime) {
        if (idleModeActive) {
          VERBOSE_PRINTF("[IDLE] GPIO wake short press ignored - manual read blocked (%s)\n", idleReasonToString(latestIdleReason));
        } else {
          VERBOSE_PRINTLN("[BUTTON] GPIO wake -> Short press -> RFID read");
          VERBOSE_PRINTF("[BTNDBG] GPIO_WAKE_SHORT_READ_START t=%lu duration=%lu\n", millis(), totalDuration);
          powerOnAndReadTagWindow(rfidOnTimeMs);
          VERBOSE_PRINTF("[BTNDBG] GPIO_WAKE_SHORT_READ_END t=%lu\n", millis());
          lastPeriodicRead = millis();
        }
      } else {
        VERBOSE_PRINTF("[BUTTON] GPIO wake -> Press too short (%lu ms < %lu ms), ignoring\n", totalDuration, minPressTime);
      }
    } else {
      // Long press - toggle dashboard mode
      Serial.println("[BUTTON] GPIO wake -> Long press -> Dashboard mode toggle");
      dashboardModeActive = !dashboardModeActive;
      saveConfigVar("dashboardModeActive", dashboardModeActive ? "true" : "false");  // Persist to flash
      
      if (dashboardModeActive) {
        Serial.println("[DASHBOARD] *** DASHBOARD MODE ACTIVATED (Button, Persistent) ***");
        Serial.println("[DASHBOARD] ESP32 will stay awake - no periodic reads");
        Serial.println("[DASHBOARD] BLE advertising started for mobile app connectivity");
        if (idleModeActive) {
          Serial.printf("[DASHBOARD] Idle reason: %s\n", idleReasonToString(latestIdleReason));
        }
        setLEDStatus(idleModeActive ? "idle" : "dashboard_active");
        startBLEAdvertising();  // Start BLE advertising for mobile apps
      } else {
        Serial.println("[DASHBOARD] *** DASHBOARD MODE DEACTIVATED (Button, Persistent) ***");
        Serial.println("[DASHBOARD] ESP32 will use light sleep - periodic reads enabled");
        Serial.println("[DASHBOARD] BLE advertising stopped");
        setLEDStatus(idleModeActive ? "idle" : "sleeping");
        stopBLEAdvertising();  // Stop BLE advertising
      }
      VERBOSE_PRINTF("[BTNDBG] GPIO_WAKE_LONG_TOGGLE t=%lu new_state=%d duration=%lu\n",
                     millis(), dashboardModeActive ? 1 : 0, totalDuration);
    }
    
    // Reset all button state flags
    buttonPressed = false;
    longPressDetected = false;
    longPressFeedbackStarted = false;
    
    // Normalize edge detector base state
    lastButtonState = digitalRead(BUTTON_PIN);

    wake_button_consumed++;
  }

  // ----- Handle TIMER wake immediately (guarantee periodic read after timer) -----
  if (timerWakePending) {
    timerWakePending = false;

    // Check if UART wake-up is also pending - if so, prioritize UART
    if (uartWakePending) {
      VERBOSE_PRINTLN("[PERIODIC] Timer wake deferred - UART wake-up has priority");
      return; // Let UART wake-up handle the processing
    }

    // Skip periodic reads when Dashboard Mode is active to maintain responsiveness
    if (dashboardAccessAllowed()) {
      VERBOSE_PRINTLN("[PERIODIC] Skipped (Dashboard Mode active)");
      lastPeriodicRead = millis(); // Reset timer to prevent immediate retry
      return; // Don't go to sleep, stay awake for dashboard
    }

    if (!rfidReadsAllowed()) {
      VERBOSE_PRINTF("[IDLE] Periodic read blocked (%s)\n", idleReasonToString(latestIdleReason));
      lastPeriodicRead = millis();
      if (!Serial.available() && !dashboardAccessAllowed()) {
        lightSleepUntilNextEvent((uint64_t)IDLE_SOC_POLL_INTERVAL_MS * 1000ULL);
      }
      return;
    }

    VERBOSE_PRINTLN("[PERIODIC] Timer wake -> trigger RFID read");
    lastPeriodicRead = millis();           // anchor schedule to now
    powerOnAndReadTagWindow(rfidOnTimeMs);
    wake_timer_consumed++;
    VERBOSE_PRINTF("[PERIODIC] RFID read completed, LED status: %s\n", currentLEDStatus.c_str());
    if (verbose) Serial.println(); // Blank line for spacing

    // Give LED status time to update before going to sleep
    if (currentLEDStatus == "reading_success") {
      // Wait for LED flash to complete by calling updateLEDStatus() repeatedly
      unsigned long startWait = millis();
      while (currentLEDStatus == "reading_success" && (millis() - startWait) < 2000) {
        updateLEDStatus();
        delay(10);
      }
    }

    if (!Serial.available() && !dashboardAccessAllowed()) {
      uint64_t sleep_us = (uint64_t)periodicIntervalMs * 1000ULL; // full interval until next slot
      lightSleepUntilNextEvent(sleep_us);
      return; // <-- handle next wake cleanly
    }
  }

  // --- Determine if periodic read is due (fallback when awake for a while) ---
  unsigned long nowMs = millis();
  bool periodicDue = (nowMs - lastPeriodicRead) >= periodicIntervalMs;
  
  // Periodic activity checkpoint for awake-loop housekeeping.
  static unsigned long lastDebugTime = 0;
  if (nowMs - lastDebugTime > 60000) { // Every 60 seconds
    lastDebugTime = nowMs;
  }
  
  // --- Watchdog: If we've been in light sleep too long without activity, force a wake ---
  static unsigned long lastActivityCheck = 0;
  if (nowMs - lastActivityCheck > 300000) { // Check every 5 minutes (reduced frequency)
    lastActivityCheck = nowMs;
    // If no serial activity for a long time, ensure we're responsive
    if (nowMs - lastCommandTime > 600000) { // No commands for 10 minutes (increased from 2 minutes)
      // Keep this checkpoint quiet during normal production operation.
    }
  }

  // --- Multi-button handling (short press = RFID read, long press = dashboard mode toggle) ---
  handleMultiButton();
  
  // --- Update LED status (handle timed status changes) ---
  updateLEDStatus();

  // --- Periodic automatic reading (fallback path) ---
  if (periodicDue) {
    // Skip periodic reads when Dashboard Mode is active to maintain responsiveness
    if (dashboardAccessAllowed()) {
      VERBOSE_PRINTLN("[PERIODIC] Timer slot -> skipped (Dashboard Mode active)");
      lastPeriodicRead = nowMs; // Reset timer to prevent immediate retry
    } else if (!rfidReadsAllowed()) {
      VERBOSE_PRINTF("[IDLE] Fallback periodic read blocked (%s)\n", idleReasonToString(latestIdleReason));
      lastPeriodicRead = nowMs;
    } else {
      VERBOSE_PRINTLN("[PERIODIC] Timer slot -> trigger RFID read");
      lastPeriodicRead = nowMs;
      powerOnAndReadTagWindow(rfidOnTimeMs);
      VERBOSE_PRINTF("[PERIODIC] Fallback RFID read completed, LED status: %s\n", currentLEDStatus.c_str());
      if (verbose) Serial.println(); // Blank line for spacing
    }
  }

  // --- Enter Light Sleep until next event (timer or button/uart) ---
  // Compute remaining time to next periodic slot
  nowMs = millis();
  unsigned long remainingMs = 0;
  if (idleModeActive && !dashboardAccessAllowed()) {
    remainingMs = IDLE_SOC_POLL_INTERVAL_MS;
  } else {
    unsigned long elapsed = nowMs - lastPeriodicRead;
    remainingMs = (elapsed < periodicIntervalMs) ? (periodicIntervalMs - elapsed) : 0UL;
  }

  // If we don't have pending serial input and nothing is immediately due, sleep
  // CRITICAL: Never sleep when dashboard mode is active
  if (!Serial.available() && !dashboardAccessAllowed() && !uartWakePending) {
    // If button is being held LOW, skip sleeping to avoid bouncing
    if (digitalRead(BUTTON_PIN) == HIGH && remainingMs > 0) { // <-- don't sleep for 0 ms
      // Ensure LED status is properly set before going to sleep
      if (currentLEDStatus == "reading_success" && ledFlashDuration > 0) {
        // If we're in a flash state, don't go to sleep yet - wait for it to complete
        return;
      }
      lightSleepUntilNextEvent((uint64_t)remainingMs * 1000ULL);
      return; // <-- next iteration will handle the wake cause immediately
    }
  } else if (dashboardAccessAllowed()) {
    // Dashboard mode is active - stay awake and don't sleep
    // Only print this message occasionally to avoid spam
    static unsigned long lastDashboardMessage = 0;
    if (millis() - lastDashboardMessage > 120000) { // Every 2 minutes
      lastDashboardMessage = millis();
      Serial.println("[DASHBOARD] Staying awake - Dashboard Mode active");
    }
  }

  // --- Dashboard mode management ---
  // Dashboard mode is controlled purely by the dashboard toggle
  // No auto-deactivation - only explicit "dashboardmode off" command can deactivate it
  // This ensures it stays active as long as the dashboard toggle is ON
  
  // --- UART wake-up timeout management ---
  // Clear UART wake-up flag after processing timeout
  if (uartWakePending && (millis() - uartWakeTime) > UART_WAKE_PROCESSING_MS) {
    uartWakePending = false;
    VERBOSE_PRINTLN("[UART] Wake-up processing timeout - clearing flag");
  }

  // --- Serial config commands (for non-Dashboard Mode or fallback) ---
  // Note: When dashboard access is allowed, Serial commands are processed at the
  // beginning of loop() for immediate response. This section handles commands
  // when dashboard access is not active or as a fallback.
  if (Serial.available()) {
    String command = Serial.readStringUntil('\n');
    command.trim();
    
    // Skip empty commands
    if (command.length() == 0) {
      return;
    }
    
    // mark host as active for sleep gating
    VERBOSE_PRINTF("[SERDBG] LOOP_RX_NORMAL t=%lu cmd='%s'\n", millis(), command.c_str());
    lastCommandTime = millis();
    
    // Immediately respond to any command to prevent sleep during processing
    Serial.println("CMD_RECEIVED");
    Serial.flush(); // Ensure the response is sent immediately
    
    // Process command using centralized function
    processSerialCommand(command);
    
    // Small delay to ensure response is fully transmitted
    delay(10);
  }
}
