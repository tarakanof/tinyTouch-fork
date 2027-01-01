#define main led_regression_main
#include "led_test.c"
#undef main

// The simulated clock also advances a few ticks per UART exchange.
static bool near(uint32_t actual, uint32_t expected) {
  return actual >= expected && actual < expected + 15;
}

static fingerprint_match_t scan(void) {
  fingerprint_match_t match;
  assert(fingerprint_try_poll_match(&match));
  (void)service_result_led();
  return match;
}

int main(void) {
  defaults(&disk_config); have_config = true;
  device_config_init(); fingerprint_init();
  command_ms[0x02] = 120; command_ms[0x04] = 90;
  command_ms[0x07] = 10; command_ms[0x03] = 20;

  fingerprint_match_t match = scan();
  assert(match.slot == 1 && match.timing.image_at_us > 0);
  assert(near(match.timing.extract_ms, 120) && near(match.timing.search_ms, 90));
  assert(!match.timing.fallback_ran && !match.timing.fallback_ms && !match.timing.extract_error);

  // "Not found" is final: no slot-by-slot pass, even if it would have matched.
  slot_match = true; search_confirm = 9; match = scan();
  assert(match.slot == 0 && !match.timing.fallback_ran && near(match.timing.search_ms, 90));

  // A search the sensor could not run still falls back to single slots, and a
  // match found that way is distinguishable from an ordinary one.
  search_confirm = 1; match = scan();
  assert(match.slot != 0 && match.timing.fallback_ran && match.timing.fallback_ms >= 30);
  slot_match = false; match = scan();
  assert(match.slot == 0 && match.timing.fallback_ran && match.timing.fallback_ms >= 40 * 30);

  // Results of an earlier scan never leak into the next one.
  extract_confirm = 6; match = scan();
  assert(match.slot == 0 && match.timing.extract_error == 6);
  assert(near(match.timing.extract_ms, 120));
  assert(!match.timing.search_ms && !match.timing.fallback_ran && !match.timing.fallback_ms);

  reject_capture = true;
  assert(!fingerprint_try_poll_match(&match) && !match.timing.image_at_us);
  return 0;
}
