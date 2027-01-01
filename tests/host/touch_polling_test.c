#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <setjmp.h>
#include <string.h>

typedef uint32_t TickType_t;
typedef struct {
  int64_t image_at_us; uint32_t extract_ms, search_ms, fallback_ms;
  bool fallback_ran; uint8_t extract_error;
} fingerprint_scan_timing_t;
typedef struct { uint16_t slot, score; fingerprint_scan_timing_t timing; } fingerprint_match_t;
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms) / 10U)
static TickType_t ticks, stop_at;
static bool usb_sensor_probe_pending;
static TickType_t usb_sensor_probe_at;
static int bounce_at; // One high sample right after a lift, or -1.
static int dropout_at, dropout_until; // Low samples while a finger stays down.
static int touch_at, lift_at, second_touch_at, prompt_at, prompt_until;
static int retry_count, attempts, matches, begins, cancels;
static bool mismatch, sensor_ready;
static int cooldown_ms;
static fingerprint_scan_timing_t timing;
static struct { const char *event; int value; } logged[256];
static int log_count;
static jmp_buf finished;

static TickType_t xTaskGetTickCount(void) { return ticks; }
static int64_t esp_timer_get_time(void) { return (int64_t)ticks * 10000; }
static void vTaskDelay(TickType_t delay) {
  assert(delay > 0); ticks += delay;
  if (ticks >= stop_at) longjmp(finished, 1);
}
static bool fingerprint_present_hint(void) {
  if ((int)ticks >= dropout_at && (int)ticks < dropout_until) return false;
  return (int)ticks >= second_touch_at || (int)ticks == bounce_at ||
      ((int)ticks >= touch_at && (lift_at < 0 || (int)ticks < lift_at));
}
static bool fingerprint_prompted_authorization_active(void) {
  return prompt_at >= 0 && (int)ticks >= prompt_at && (int)ticks < prompt_until;
}
static int fingerprint_count(void) { return 1; }
static void fingerprint_led_service(void) {}
static bool fingerprint_is_ready(void) { return sensor_ready; }
static bool fingerprint_recover(void) { sensor_ready = true; return true; }
static void fingerprint_wait_for_touch(void) { vTaskDelay(1); }
static int device_config_touch_cooldown_ms(void) { return cooldown_ms; }
static void touch_pin_hid_log_event(const char *event, int value) {
  assert(log_count < 256); logged[log_count].event = event; logged[log_count++].value = value;
}
// The single recorded value, or -1 when the event was never logged.
static int logged_value(const char *event) {
  int value = -1, seen = 0;
  for (int i = 0; i < log_count; i++)
    if (strcmp(logged[i].event, event) == 0) { value = logged[i].value; seen++; }
  assert(seen <= 1); return value;
}
static void usb_ccid_touch_begin(void) { begins++; }
static void usb_ccid_touch_cancel(void) { cancels++; }
static bool fingerprint_try_poll_match(fingerprint_match_t *match) {
  attempts++; *match = (fingerprint_match_t){0};
  if (attempts <= retry_count) return false;
  if (!mismatch) *match = (fingerprint_match_t){.slot = 1, .score = 99};
  match->timing = timing;
  if (timing.image_at_us) match->timing.image_at_us = esp_timer_get_time();
  return true;
}
static void handle_fingerprint_match(fingerprint_match_t match) {
  assert(match.slot == 1); matches++;
}

/* state */
/* task */

static void reset(void) {
  ticks = 0; stop_at = 200; touch_at = 10; lift_at = prompt_at = -1;
  second_touch_at = 10000;
  prompt_until = 0; retry_count = attempts = matches = begins = cancels = 0;
  mismatch = usb_sensor_probe_pending = false; sensor_ready = true;
  bounce_at = -1; dropout_at = dropout_until = -1; cooldown_ms = 50; log_count = 0; timing = (fingerprint_scan_timing_t){0};
}
static void run(void) {
  if (!setjmp(finished)) touch_hid_task(NULL);
}

int main(void) {
  // A static high input at startup never authorizes a capture.
  reset(); touch_at = 0; run();
  assert(attempts == 0 && matches == 0 && begins == 0);

  // Fresh presence starts matching independently of USB endpoint polling.
  // Busy UART/image-not-ready retries do not consume the touch edge.
  reset(); retry_count = 3; run();
  assert(attempts == 4 && matches == 1 && begins == 1 && cancels == 0);

  // One completed mismatch consumes the edge even with a held finger.
  reset(); mismatch = true; run();
  assert(attempts == 1 && matches == 0 && cancels == 1);

  // A permanently busy sensor has a bounded retry window.
  reset(); retry_count = 10000; run();
  assert(attempts <= 75 && attempts > 1 && matches == 0 && cancels == 1);

  // Lift and foreground authorization each cancel a pending background
  // capture. Returning from AUTH with the same finger held cannot type.
  reset(); retry_count = 10000; lift_at = 15; run();
  assert(attempts == 5 && matches == 0 && cancels == 1);
  reset(); retry_count = 10000; prompt_at = 15; prompt_until = 30; run();
  assert(attempts == 5 && matches == 0 && cancels == 1);

  // Cooldown and an observed lift allow a subsequent touch to match once.
  reset(); lift_at = 15; second_touch_at = 30; run();
  assert(matches == 2 && attempts == 2);
  reset(); sensor_ready = false; run();
  assert(attempts == 1 && matches == 1);

  // A touch that did nothing must not cost the next one. The second finger
  // arrives well inside the 800 ms cooldown and stays down.
  for (int gap = 1; gap <= 80; gap++) {
    reset(); cooldown_ms = 800; stop_at = 400; retry_count = 8;
    lift_at = 18; second_touch_at = lift_at + gap; run();
    assert(cancels == 1 && begins == 2 && matches == 1);
    reset(); cooldown_ms = 800; stop_at = 400; mismatch = true;
    lift_at = 18; second_touch_at = lift_at + gap; run();
    // After a completed scan, a gap shorter than the debounce is not a lift.
    assert(begins == (gap < 5 ? 1 : 2) && attempts == begins && matches == 0);
  }
  // Contact bounce right after a cancelled touch is absorbed, not scanned.
  reset(); cooldown_ms = 800; retry_count = 10000;
  lift_at = 15; second_touch_at = 16; stop_at = 19; run();
  assert(begins == 1);
  // So is bounce when a finger held long after its rejection, or after the
  // capture window expired, finally lifts: debounce runs from the lift.
  for (int bounce = 1; bounce <= 4; bounce++) {
    reset(); cooldown_ms = 800; stop_at = 300; mismatch = true;
    lift_at = 60; bounce_at = lift_at + bounce; run();
    assert(begins == 1 && attempts == 1);
    reset(); cooldown_ms = 800; stop_at = 300; retry_count = 10000;
    lift_at = 120; bounce_at = lift_at + bounce; run();
    assert(begins == 1 && cancels == 1);
  }
  // A dropout does not rescan a finger that stays down after its rejection or
  // after the capture window expired.
  for (int length = 1; length <= 4; length++) {
    reset(); cooldown_ms = 800; stop_at = 300; mismatch = true;
    dropout_at = 60; dropout_until = dropout_at + length; run();
    assert(begins == 1 && attempts == 1);
    reset(); cooldown_ms = 800; stop_at = 300; retry_count = 10000;
    dropout_at = 120; dropout_until = dropout_at + length; run();
    assert(begins == 1 && cancels == 1);
    // Losing contact before the first image is different: the finger settling
    // back is captured without another lift.
    reset(); cooldown_ms = 800; stop_at = 300; retry_count = 3;
    dropout_at = 12; dropout_until = dropout_at + length; run();
    assert(begins == 2 && cancels == 1 && matches == 1);
  }
  // A held finger still needs a lift after the capture window expires.
  reset(); cooldown_ms = 800; stop_at = 400; retry_count = 10000; run();
  assert(begins == 1 && cancels == 1);

  // After a match the cooldown holds, and a touch made during it stays
  // ignored while held, so one unlock cannot type twice.
  reset(); cooldown_ms = 800; stop_at = 400; lift_at = 15; second_touch_at = 45; run();
  assert(matches == 1 && begins == 1);
  reset(); cooldown_ms = 800; stop_at = 400; lift_at = 15; second_touch_at = 100; run();
  assert(matches == 2 && begins == 2);
  // The same holds when a foreground command consumed the touch.
  reset(); cooldown_ms = 800; stop_at = 200; prompt_at = 5; prompt_until = 12;
  lift_at = 15; second_touch_at = 30; run();
  assert(matches == 0 && begins == 0);

  // Scan steps are logged once per touch; the fallback only when it ran.
  reset(); retry_count = 3;
  timing = (fingerprint_scan_timing_t){.image_at_us = 1, .extract_ms = 120, .search_ms = 90}; run();
  assert(logged_value("scan_image_ms") == 30 && logged_value("scan_image_tries") == 4);
  assert(logged_value("scan_extract_ms") == 120 && logged_value("scan_search_ms") == 90);
  assert(logged_value("scan_fallback_ms") == -1 && logged_value("scan_extract_error") == -1);
  reset(); mismatch = true;
  timing = (fingerprint_scan_timing_t){.image_at_us = 1, .search_ms = 90, .fallback_ms = 1100, .fallback_ran = true}; run();
  assert(logged_value("finger_no_match") == 0 && logged_value("scan_fallback_ms") == 1100);
  reset(); mismatch = true;
  timing = (fingerprint_scan_timing_t){.image_at_us = 1, .extract_ms = 80, .extract_error = 6}; run();
  assert(logged_value("scan_extract_error") == 6 && logged_value("scan_search_ms") == -1);
  // A transport failure before any image has no steps to report.
  reset(); mismatch = true; run();
  assert(logged_value("finger_no_match") == 0 && logged_value("scan_image_ms") == -1);
  return 0;
}
