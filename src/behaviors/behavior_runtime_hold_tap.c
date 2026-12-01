/*
 * Copyright (c) 2020 The ZMK Contributors
 * Copyright (c) 2026 lionexile-cpu
 *
 * SPDX-License-Identifier: MIT
 *
 * Runtime-configurable hold-tap.
 *
 * Derived from ZMK's app/src/behaviors/behavior_hold_tap.c
 * (cormoran/zmk @ e5c9b6915b56801193e359dd9bad4a167ce0d1b8). The decision
 * logic is unchanged; the differences are:
 *   - every tunable (flavor, timings, flags, key position lists) lives in a
 *     per-instance RAM struct (struct rht_params) instead of the const config,
 *   - the tunables are optionally registered as zmk-feature-custom-settings
 *     entries so they persist across reboot and can be edited from DYA Studio,
 *   - all global state is static and the event listener is renamed, so the
 *     file can never clash with the stock driver at link time.
 */

#define DT_DRV_COMPAT zmk_behavior_runtime_hold_tap

#include <stdlib.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/sys/util.h>
#include <drivers/behavior.h>
#include <zmk/keys.h>
#include <dt-bindings/zmk/keys.h>
#include <zephyr/logging/log.h>
#include <zmk/behavior.h>
#include <zmk/matrix.h>
#include <zmk/endpoints.h>
#include <zmk/event_manager.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/events/keycode_state_changed.h>
#if IS_ENABLED(CONFIG_ZMK_POINTING)
#include <zephyr/input/input.h>
#endif

#if IS_ENABLED(CONFIG_ZMK_RUNTIME_HOLD_TAP_SETTINGS)
#include <zephyr/settings/settings.h>
#include <cormoran/zmk/custom_settings.h>
#if IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)
#include <zmk/studio/custom.h>
#endif
#endif

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

/*
 * Two hold-tap drivers would each capture position events on their own and
 * fight over them, so every hold-tap of the keyboard must use this driver.
 * Switch &lt/&mt with <behaviors/runtime_hold_tap.dtsi> and define custom
 * hold-taps with compatible = "zmk,behavior-runtime-hold-tap".
 */
BUILD_ASSERT(!DT_HAS_COMPAT_STATUS_OKAY(zmk_behavior_hold_tap),
             "zmk-feature-runtime-holdtap: some hold-tap still uses compatible "
             "\"zmk,behavior-hold-tap\". Include <behaviors/runtime_hold_tap.dtsi> after "
             "<behaviors.dtsi> and use compatible = \"zmk,behavior-runtime-hold-tap\" for "
             "every custom hold-tap.");

#define ZMK_BHV_HOLD_TAP_MAX_HELD CONFIG_ZMK_RUNTIME_HOLD_TAP_MAX_HELD
#define ZMK_BHV_HOLD_TAP_MAX_CAPTURED_EVENTS CONFIG_ZMK_RUNTIME_HOLD_TAP_MAX_CAPTURED_EVENTS

// increase if you have keyboard with more keys.
#define ZMK_BHV_HOLD_TAP_POSITION_NOT_USED 9999

// Bitmap of key positions (hold-trigger-key-positions / ignore-key-positions).
#define RHT_POSITION_BITMAP_BYTES DIV_ROUND_UP(ZMK_KEYMAP_LEN, 8)

enum flavor {
    FLAVOR_HOLD_PREFERRED,
    FLAVOR_BALANCED,
    FLAVOR_TAP_PREFERRED,
    FLAVOR_TAP_UNLESS_INTERRUPTED,
};

#define RHT_FLAVOR_COUNT 4

enum status {
    STATUS_UNDECIDED,
    STATUS_TAP,
    STATUS_HOLD_INTERRUPT,
    STATUS_HOLD_TIMER,
};

enum decision_moment {
    HT_KEY_DOWN,
    HT_KEY_UP,
    HT_OTHER_KEY_DOWN,
    HT_OTHER_KEY_UP,
    HT_TIMER_EVENT,
    HT_QUICK_TAP,
    // The pointing device moved while undecided (hold-on-pointer-move).
    HT_POINTER_MOVE,
};

// Runtime-mutable tunables of one hold-tap instance.
struct rht_params {
    int32_t tapping_term_ms;
    int32_t quick_tap_ms;
    int32_t require_prior_idle_ms;
    enum flavor flavor;
    bool hold_while_undecided;
    bool hold_while_undecided_linger;
    bool retro_tap;
    bool hold_trigger_on_release;
    // true when hold-trigger-key-positions is non-empty (positional hold-tap enabled)
    bool hold_trigger_enabled;
    uint8_t hold_trigger_positions[RHT_POSITION_BITMAP_BYTES];
    uint8_t ignore_positions[RHT_POSITION_BITMAP_BYTES];
};

#if IS_ENABLED(CONFIG_ZMK_RUNTIME_HOLD_TAP_SETTINGS)
struct rht_instance_settings {
    const struct zmk_custom_setting *flavor;
    const struct zmk_custom_setting *tapping_term_ms;
    const struct zmk_custom_setting *quick_tap_ms;
    const struct zmk_custom_setting *require_prior_idle_ms;
    const struct zmk_custom_setting *retro_tap;
    const struct zmk_custom_setting *hold_trigger_on_release;
    const struct zmk_custom_setting *hold_while_undecided;
    const struct zmk_custom_setting *hold_while_undecided_linger;
    const struct zmk_custom_setting *hold_trigger_key_positions;
    const struct zmk_custom_setting *ignore_key_positions;
};
#endif

struct behavior_hold_tap_config {
    char *hold_behavior_dev;
    char *tap_behavior_dev;
    // Devicetree defaults (used at boot and as the custom-settings defaults).
    int32_t default_tapping_term_ms;
    int32_t default_quick_tap_ms;
    int32_t default_require_prior_idle_ms;
    enum flavor default_flavor;
    bool default_hold_while_undecided;
    bool default_hold_while_undecided_linger;
    bool default_retro_tap;
    bool default_hold_trigger_on_release;
    size_t default_hold_trigger_key_positions_len;
    const int32_t *default_hold_trigger_key_positions;
    size_t default_ignore_key_positions_len;
    const int32_t *default_ignore_key_positions;
    // Pointer travel (sum of |REL_X|+|REL_Y| counts) that decides HOLD while
    // undecided; 0 disables. See hold-on-pointer-move in the binding.
    int32_t pointer_hold_threshold;
#if IS_ENABLED(CONFIG_ZMK_RUNTIME_HOLD_TAP_SETTINGS)
    const struct rht_instance_settings *settings;
#endif
};

struct behavior_hold_tap_data {
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    struct behavior_parameter_metadata_set set;
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    struct rht_params params;
};

// this data is specific for each hold-tap
struct active_hold_tap {
    int32_t position;
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
    uint8_t source;
#endif
    uint32_t param_hold;
    uint32_t param_tap;
    int64_t timestamp;
    enum status status;
    const struct behavior_hold_tap_config *config;
    const struct rht_params *params;
    struct k_work_delayable work;
    bool work_is_cancelled;

    // initialized to -1, which is to be interpreted as "no other key has been pressed yet"
    int32_t position_of_first_other_key_pressed;
};

static inline bool rht_bitmap_test(const uint8_t *bitmap, int32_t position) {
    if (position < 0 || position >= ZMK_KEYMAP_LEN) {
        return false;
    }
    return (bitmap[position / 8] & BIT(position % 8)) != 0;
}

static inline void rht_bitmap_set(uint8_t *bitmap, int32_t position) {
    if (position < 0 || position >= ZMK_KEYMAP_LEN) {
        return;
    }
    bitmap[position / 8] |= BIT(position % 8);
}

// The undecided hold tap is the hold tap that needs to be decided before
// other keypress events can be released. While the undecided_hold_tap is
// not NULL, most events are captured in captured_events.
// After the hold_tap is decided, it will stay in the active_hold_taps until
// its key-up has been processed and the delayed work is cleaned up.
static struct active_hold_tap *undecided_hold_tap = NULL;
static struct active_hold_tap active_hold_taps[ZMK_BHV_HOLD_TAP_MAX_HELD] = {};
// We capture most position_state_changed events and some modifiers_state_changed events.

enum captured_event_tag {
    ET_NONE,
    ET_POS_CHANGED,
    ET_CODE_CHANGED,
};

union captured_event_data {
    struct zmk_position_state_changed_event position;
    struct zmk_keycode_state_changed_event keycode;
};

struct captured_event {
    enum captured_event_tag tag;
    union captured_event_data data;
};

static struct captured_event captured_events[ZMK_BHV_HOLD_TAP_MAX_CAPTURED_EVENTS] = {};

// Keep track of which key was tapped most recently for the standard, if it is a hold-tap
// a position, will be given, if not it will just be INT32_MIN
struct last_tapped {
    int32_t position;
    int64_t timestamp;
};

// Set time stamp to large negative number initially for test suites, but not
// int64 min since it will overflow if -1 is added
static struct last_tapped last_tapped = {INT32_MIN, INT32_MIN};

static void store_last_tapped(int64_t timestamp) {
    if (timestamp > last_tapped.timestamp) {
        last_tapped.position = INT32_MIN;
        last_tapped.timestamp = timestamp;
    }
}

static void store_last_hold_tapped(struct active_hold_tap *hold_tap) {
    last_tapped.position = hold_tap->position;
    last_tapped.timestamp = hold_tap->timestamp;
}

static bool is_quick_tap(struct active_hold_tap *hold_tap) {
    if ((last_tapped.timestamp + hold_tap->params->require_prior_idle_ms) > hold_tap->timestamp) {
        return true;
    } else {
        return (last_tapped.position == hold_tap->position) &&
               (last_tapped.timestamp + hold_tap->params->quick_tap_ms) > hold_tap->timestamp;
    }
}

static int capture_event(struct captured_event *data) {
    for (int i = 0; i < ZMK_BHV_HOLD_TAP_MAX_CAPTURED_EVENTS; i++) {
        if (captured_events[i].tag == ET_NONE) {
            captured_events[i] = *data;
            return 0;
        }
    }
    return -ENOMEM;
}

static bool have_captured_keydown_event(uint32_t position) {
    for (int i = 0; i < ZMK_BHV_HOLD_TAP_MAX_CAPTURED_EVENTS; i++) {
        struct captured_event *ev = &captured_events[i];
        if (ev->tag == ET_NONE) {
            return false;
        }

        if (ev->tag != ET_POS_CHANGED) {
            continue;
        }

        if (ev->data.position.data.position == position && ev->data.position.data.state) {
            return true;
        }
    }
    return false;
}

const struct zmk_listener zmk_listener_behavior_runtime_hold_tap;

static void release_captured_events() {
    if (undecided_hold_tap != NULL) {
        return;
    }

    // We use a trick to prevent copying the captured_events array.
    //
    // Events for different mod-tap instances are separated by a NULL pointer.
    //
    // The first event popped will never be caught by the next active hold-tap
    // because to start capturing a mod-tap-key-down event must first completely
    // go through the events queue.
    //
    // Example of this release process;
    // [mt2_down, k1_down, k1_up, mt2_up, null, ...]
    //  ^
    // mt2_down position event isn't captured because no hold-tap is active.
    // mt2_down behavior event is handled, now we have an undecided hold-tap
    // [null, k1_down, k1_up, mt2_up, null, ...]
    //        ^
    // k1_down  is captured by the mt2 mod-tap
    // !note that searches for find_captured_keydown_event by the mt2 behavior will stop at the
    // first null encountered [mt1_down, null, k1_up, mt2_up, null, ...]
    //                  ^
    // k1_up event is captured by the new hold-tap:
    // [k1_down, k1_up, null, mt2_up, null, ...]
    //                        ^
    // mt2_up event is not captured but causes release of mt2 behavior
    // [k1_down, k1_up, null, null, null, ...]
    // now mt2 will start releasing it's own captured positions.
    for (int i = 0; i < ZMK_BHV_HOLD_TAP_MAX_CAPTURED_EVENTS; i++) {
        struct captured_event *captured_event = &captured_events[i];
        enum captured_event_tag tag = captured_event->tag;

        if (tag == ET_NONE) {
            return;
        }

        captured_events[i].tag = ET_NONE;
        if (undecided_hold_tap != NULL) {
            k_msleep(10);
        }

        switch (tag) {
        case ET_CODE_CHANGED:
            LOG_DBG("Releasing mods changed event 0x%02X %s",
                    captured_event->data.keycode.data.keycode,
                    (captured_event->data.keycode.data.state ? "pressed" : "released"));
            ZMK_EVENT_RAISE_AT(captured_event->data.keycode, behavior_runtime_hold_tap);
            break;
        case ET_POS_CHANGED:
            LOG_DBG("Releasing key position event for position %d %s",
                    captured_event->data.position.data.position,
                    (captured_event->data.position.data.state ? "pressed" : "released"));
            ZMK_EVENT_RAISE_AT(captured_event->data.position, behavior_runtime_hold_tap);
            break;
        default:
            LOG_ERR("Unhandled captured event type");
            break;
        }
    }
}

static struct active_hold_tap *find_hold_tap(uint32_t position) {
    for (int i = 0; i < ZMK_BHV_HOLD_TAP_MAX_HELD; i++) {
        if (active_hold_taps[i].position == position) {
            return &active_hold_taps[i];
        }
    }
    return NULL;
}

static struct active_hold_tap *store_hold_tap(struct zmk_behavior_binding_event *event,
                                              uint32_t param_hold, uint32_t param_tap,
                                              const struct behavior_hold_tap_config *config,
                                              const struct rht_params *params) {
    for (int i = 0; i < ZMK_BHV_HOLD_TAP_MAX_HELD; i++) {
        if (active_hold_taps[i].position != ZMK_BHV_HOLD_TAP_POSITION_NOT_USED) {
            continue;
        }
        active_hold_taps[i].position = event->position;
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        active_hold_taps[i].source = event->source;
#endif
        active_hold_taps[i].status = STATUS_UNDECIDED;
        active_hold_taps[i].config = config;
        active_hold_taps[i].params = params;
        active_hold_taps[i].param_hold = param_hold;
        active_hold_taps[i].param_tap = param_tap;
        active_hold_taps[i].timestamp = event->timestamp;
        active_hold_taps[i].position_of_first_other_key_pressed = -1;
        return &active_hold_taps[i];
    }
    return NULL;
}

static void clear_hold_tap(struct active_hold_tap *hold_tap) {
    hold_tap->position = ZMK_BHV_HOLD_TAP_POSITION_NOT_USED;
    hold_tap->status = STATUS_UNDECIDED;
    hold_tap->work_is_cancelled = false;
}

static void decide_balanced(struct active_hold_tap *hold_tap, enum decision_moment event) {
    switch (event) {
    case HT_KEY_UP:
        hold_tap->status = STATUS_TAP;
        return;
    case HT_OTHER_KEY_UP:
        hold_tap->status = STATUS_HOLD_INTERRUPT;
        return;
    case HT_TIMER_EVENT:
        hold_tap->status = STATUS_HOLD_TIMER;
        return;
    case HT_QUICK_TAP:
        hold_tap->status = STATUS_TAP;
        return;
    default:
        return;
    }
}

static void decide_tap_preferred(struct active_hold_tap *hold_tap, enum decision_moment event) {
    switch (event) {
    case HT_KEY_UP:
        hold_tap->status = STATUS_TAP;
        return;
    case HT_TIMER_EVENT:
        hold_tap->status = STATUS_HOLD_TIMER;
        return;
    case HT_QUICK_TAP:
        hold_tap->status = STATUS_TAP;
        return;
    default:
        return;
    }
}

static void decide_tap_unless_interrupted(struct active_hold_tap *hold_tap,
                                          enum decision_moment event) {
    switch (event) {
    case HT_KEY_UP:
        hold_tap->status = STATUS_TAP;
        return;
    case HT_OTHER_KEY_DOWN:
        hold_tap->status = STATUS_HOLD_INTERRUPT;
        return;
    case HT_TIMER_EVENT:
        hold_tap->status = STATUS_TAP;
        return;
    case HT_QUICK_TAP:
        hold_tap->status = STATUS_TAP;
        return;
    default:
        return;
    }
}

static void decide_hold_preferred(struct active_hold_tap *hold_tap, enum decision_moment event) {
    switch (event) {
    case HT_KEY_UP:
        hold_tap->status = STATUS_TAP;
        return;
    case HT_OTHER_KEY_DOWN:
        hold_tap->status = STATUS_HOLD_INTERRUPT;
        return;
    case HT_TIMER_EVENT:
        hold_tap->status = STATUS_HOLD_TIMER;
        return;
    case HT_QUICK_TAP:
        hold_tap->status = STATUS_TAP;
        return;
    default:
        return;
    }
}

static inline const char *flavor_str(enum flavor flavor) {
    switch (flavor) {
    case FLAVOR_HOLD_PREFERRED:
        return "hold-preferred";
    case FLAVOR_BALANCED:
        return "balanced";
    case FLAVOR_TAP_PREFERRED:
        return "tap-preferred";
    case FLAVOR_TAP_UNLESS_INTERRUPTED:
        return "tap-unless-interrupted";
    default:
        return "UNKNOWN FLAVOR";
    }
}

static inline const char *status_str(enum status status) {
    switch (status) {
    case STATUS_UNDECIDED:
        return "undecided";
    case STATUS_HOLD_TIMER:
        return "hold-timer";
    case STATUS_HOLD_INTERRUPT:
        return "hold-interrupt";
    case STATUS_TAP:
        return "tap";
    default:
        return "UNKNOWN STATUS";
    }
}

static inline const char *decision_moment_str(enum decision_moment decision_moment) {
    switch (decision_moment) {
    case HT_KEY_UP:
        return "key-up";
    case HT_OTHER_KEY_DOWN:
        return "other-key-down";
    case HT_OTHER_KEY_UP:
        return "other-key-up";
    case HT_QUICK_TAP:
        return "quick-tap";
    case HT_TIMER_EVENT:
        return "timer";
    case HT_POINTER_MOVE:
        return "pointer-move";
    default:
        return "UNKNOWN STATUS";
    }
}

static int press_hold_binding(struct active_hold_tap *hold_tap) {
    struct zmk_behavior_binding_event event = {
        .position = hold_tap->position,
        .timestamp = hold_tap->timestamp,
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        .source = hold_tap->source,
#endif
    };

    struct zmk_behavior_binding binding = {.behavior_dev = hold_tap->config->hold_behavior_dev,
                                           .param1 = hold_tap->param_hold};
    return zmk_behavior_invoke_binding(&binding, event, true);
}

static int press_tap_binding(struct active_hold_tap *hold_tap) {
    struct zmk_behavior_binding_event event = {
        .position = hold_tap->position,
        .timestamp = hold_tap->timestamp,
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        .source = hold_tap->source,
#endif
    };

    struct zmk_behavior_binding binding = {.behavior_dev = hold_tap->config->tap_behavior_dev,
                                           .param1 = hold_tap->param_tap};
    store_last_hold_tapped(hold_tap);
    return zmk_behavior_invoke_binding(&binding, event, true);
}

static int release_hold_binding(struct active_hold_tap *hold_tap) {
    struct zmk_behavior_binding_event event = {
        .position = hold_tap->position,
        .timestamp = hold_tap->timestamp,
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        .source = hold_tap->source,
#endif
    };

    struct zmk_behavior_binding binding = {.behavior_dev = hold_tap->config->hold_behavior_dev,
                                           .param1 = hold_tap->param_hold};
    return zmk_behavior_invoke_binding(&binding, event, false);
}

static int release_tap_binding(struct active_hold_tap *hold_tap) {
    struct zmk_behavior_binding_event event = {
        .position = hold_tap->position,
        .timestamp = hold_tap->timestamp,
#if IS_ENABLED(CONFIG_ZMK_SPLIT)
        .source = hold_tap->source,
#endif
    };

    struct zmk_behavior_binding binding = {.behavior_dev = hold_tap->config->tap_behavior_dev,
                                           .param1 = hold_tap->param_tap};
    return zmk_behavior_invoke_binding(&binding, event, false);
}

static int press_binding(struct active_hold_tap *hold_tap) {
    if (hold_tap->params->retro_tap && hold_tap->status == STATUS_HOLD_TIMER) {
        return 0;
    }

    if (hold_tap->status == STATUS_HOLD_TIMER || hold_tap->status == STATUS_HOLD_INTERRUPT) {
        if (hold_tap->params->hold_while_undecided) {
            // the hold is already active, so we don't need to press it again
            return 0;
        } else {
            return press_hold_binding(hold_tap);
        }
    } else {
        if (hold_tap->params->hold_while_undecided &&
            !hold_tap->params->hold_while_undecided_linger) {
            // time to release the hold before pressing the tap
            release_hold_binding(hold_tap);
        }
        return press_tap_binding(hold_tap);
    }
}

static int release_binding(struct active_hold_tap *hold_tap) {
    if (hold_tap->params->retro_tap && hold_tap->status == STATUS_HOLD_TIMER) {
        return 0;
    }

    if (hold_tap->status == STATUS_HOLD_TIMER || hold_tap->status == STATUS_HOLD_INTERRUPT) {
        return release_hold_binding(hold_tap);
    } else {
        return release_tap_binding(hold_tap);
    }
}

static bool is_first_other_key_pressed_trigger_key(struct active_hold_tap *hold_tap) {
    return rht_bitmap_test(hold_tap->params->hold_trigger_positions,
                           hold_tap->position_of_first_other_key_pressed);
}

// Force a tap decision if the positional conditions for a hold decision are not met.
static void decide_positional_hold(struct active_hold_tap *hold_tap) {
    // Only force a tap decision if the positional hold/tap feature is enabled.
    if (!hold_tap->params->hold_trigger_enabled) {
        return;
    }

    // Only force a tap decision if another key was pressed after
    // the hold/tap key.
    if (hold_tap->position_of_first_other_key_pressed == -1) {
        return;
    }

    // Only force a tap decision if the first other key to be pressed
    // (after the hold/tap key) is not one of the trigger keys.
    if (is_first_other_key_pressed_trigger_key(hold_tap)) {
        return;
    }

    // Since the positional key conditions have failed, force a TAP decision.
    hold_tap->status = STATUS_TAP;
}

static void decide_hold_tap(struct active_hold_tap *hold_tap,
                            enum decision_moment decision_moment) {
    if (hold_tap->status != STATUS_UNDECIDED) {
        return;
    }

    if (hold_tap != undecided_hold_tap) {
        LOG_DBG("ERROR found undecided tap hold that is not the active tap hold");
        return;
    }

    if (hold_tap->params->hold_while_undecided && decision_moment == HT_KEY_DOWN) {
        LOG_DBG("%d hold behavior pressed while undecided", hold_tap->position);
        press_hold_binding(hold_tap);
        return;
    }

    // If the hold-tap behavior is still undecided, attempt to decide it.
    if (decision_moment == HT_POINTER_MOVE) {
        // Moving the pointer while holding is always a hold (e.g. scroll layer).
        hold_tap->status = STATUS_HOLD_TIMER;
    } else
        switch (hold_tap->params->flavor) {
    case FLAVOR_HOLD_PREFERRED:
        decide_hold_preferred(hold_tap, decision_moment);
        break;
    case FLAVOR_BALANCED:
        decide_balanced(hold_tap, decision_moment);
        break;
    case FLAVOR_TAP_PREFERRED:
        decide_tap_preferred(hold_tap, decision_moment);
        break;
    case FLAVOR_TAP_UNLESS_INTERRUPTED:
        decide_tap_unless_interrupted(hold_tap, decision_moment);
        break;
    }

    if (hold_tap->status == STATUS_UNDECIDED) {
        return;
    }

    if (decision_moment != HT_POINTER_MOVE) {
        decide_positional_hold(hold_tap);
    }

    // Since the hold-tap has been decided, clean up undecided_hold_tap and
    // execute the decided behavior.
    LOG_DBG("%d decided %s (%s decision moment %s)", hold_tap->position,
            status_str(hold_tap->status), flavor_str(hold_tap->params->flavor),
            decision_moment_str(decision_moment));
    undecided_hold_tap = NULL;
    press_binding(hold_tap);
    release_captured_events();
}

#if IS_ENABLED(CONFIG_ZMK_POINTING)
// hold-on-pointer-move: moving the trackball/trackpad while a hold-tap is
// undecided decides it as HOLD. Input callbacks run on the input thread, so the
// decision itself is deferred to the system work queue, where all other
// hold-tap processing happens.
static struct active_hold_tap *rht_pointer_target;
static int64_t rht_pointer_target_ts;
static int32_t rht_pointer_travel;

static void rht_pointer_work_cb(struct k_work *work) {
    ARG_UNUSED(work);
    struct active_hold_tap *hold_tap = undecided_hold_tap;
    if (hold_tap == NULL || hold_tap != rht_pointer_target ||
        hold_tap->timestamp != rht_pointer_target_ts) {
        return;
    }
    decide_hold_tap(hold_tap, HT_POINTER_MOVE);
}

static K_WORK_DEFINE(rht_pointer_work, rht_pointer_work_cb);

static void rht_pointer_input_cb(struct input_event *evt, void *user_data) {
    ARG_UNUSED(user_data);
    if (evt->type != INPUT_EV_REL || (evt->code != INPUT_REL_X && evt->code != INPUT_REL_Y)) {
        return;
    }
    struct active_hold_tap *hold_tap = undecided_hold_tap;
    if (hold_tap == NULL || hold_tap->config->pointer_hold_threshold <= 0) {
        return;
    }
    if (hold_tap != rht_pointer_target || hold_tap->timestamp != rht_pointer_target_ts) {
        rht_pointer_target = hold_tap;
        rht_pointer_target_ts = hold_tap->timestamp;
        rht_pointer_travel = 0;
    }
    rht_pointer_travel += abs(evt->value);
    if (rht_pointer_travel >= hold_tap->config->pointer_hold_threshold) {
        k_work_submit(&rht_pointer_work);
    }
}

INPUT_CALLBACK_DEFINE(NULL, rht_pointer_input_cb, NULL);
#endif // IS_ENABLED(CONFIG_ZMK_POINTING)

static void decide_retro_tap(struct active_hold_tap *hold_tap) {
    if (!hold_tap->params->retro_tap) {
        return;
    }
    if (hold_tap->status == STATUS_HOLD_TIMER) {
        release_binding(hold_tap);
        LOG_DBG("%d retro tap", hold_tap->position);
        hold_tap->status = STATUS_TAP;
        press_binding(hold_tap);
        return;
    }
}

static void update_hold_status_for_retro_tap(uint32_t ignore_position) {
    for (int i = 0; i < ZMK_BHV_HOLD_TAP_MAX_HELD; i++) {
        struct active_hold_tap *hold_tap = &active_hold_taps[i];
        if (hold_tap->position == ignore_position ||
            hold_tap->position == ZMK_BHV_HOLD_TAP_POSITION_NOT_USED ||
            hold_tap->params->retro_tap == false) {
            continue;
        }
        if (hold_tap->status == STATUS_HOLD_TIMER) {
            LOG_DBG("Update hold tap %d status to hold-interrupt", hold_tap->position);
            hold_tap->status = STATUS_HOLD_INTERRUPT;
            press_binding(hold_tap);
        }
    }
}

static int on_hold_tap_binding_pressed(struct zmk_behavior_binding *binding,
                                       struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct behavior_hold_tap_config *cfg = dev->config;
    struct behavior_hold_tap_data *data = dev->data;

    if (undecided_hold_tap != NULL) {
        LOG_DBG("ERROR another hold-tap behavior is undecided.");
        // if this happens, make sure the behavior events occur AFTER other position events.
        return ZMK_BEHAVIOR_OPAQUE;
    }

    struct active_hold_tap *hold_tap =
        store_hold_tap(&event, binding->param1, binding->param2, cfg, &data->params);

    if (hold_tap == NULL) {
        LOG_ERR("unable to store hold-tap info, did you press more than %d hold-taps?",
                ZMK_BHV_HOLD_TAP_MAX_HELD);
        return ZMK_BEHAVIOR_OPAQUE;
    }

    LOG_DBG("%d new undecided hold_tap", event.position);
    undecided_hold_tap = hold_tap;

    if (is_quick_tap(hold_tap)) {
        decide_hold_tap(hold_tap, HT_QUICK_TAP);
    }

    decide_hold_tap(hold_tap, HT_KEY_DOWN);

    // if this behavior was queued we have to adjust the timer to only
    // wait for the remaining time.
    int32_t tapping_term_ms_left =
        (hold_tap->timestamp + hold_tap->params->tapping_term_ms) - k_uptime_get();
    k_work_schedule(&hold_tap->work, K_MSEC(tapping_term_ms_left));

    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_hold_tap_binding_released(struct zmk_behavior_binding *binding,
                                        struct zmk_behavior_binding_event event) {
    struct active_hold_tap *hold_tap = find_hold_tap(event.position);
    if (hold_tap == NULL) {
        LOG_ERR("ACTIVE_HOLD_TAP_CLEANED_UP_TOO_EARLY");
        return ZMK_BEHAVIOR_OPAQUE;
    }

    // If these events were queued, the timer event may be queued too late or not at all.
    // We insert a timer event before the TH_KEY_UP event to verify.
    int work_cancel_result = k_work_cancel_delayable(&hold_tap->work);
    if (event.timestamp > (hold_tap->timestamp + hold_tap->params->tapping_term_ms)) {
        decide_hold_tap(hold_tap, HT_TIMER_EVENT);
    }

    decide_hold_tap(hold_tap, HT_KEY_UP);
    decide_retro_tap(hold_tap);
    release_binding(hold_tap);

    if (hold_tap->params->hold_while_undecided && hold_tap->params->hold_while_undecided_linger) {
        release_hold_binding(hold_tap);
    }

    if (work_cancel_result == -EINPROGRESS) {
        // let the timer handler clean up
        // if we'd clear now, the timer may call back for an uninitialized active_hold_tap.
        LOG_DBG("%d hold-tap timer work in event queue", event.position);
        hold_tap->work_is_cancelled = true;
    } else {
        LOG_DBG("%d cleaning up hold-tap", event.position);
        clear_hold_tap(hold_tap);
    }

    return ZMK_BEHAVIOR_OPAQUE;
}

#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
static int hold_tap_parameter_metadata(const struct device *hold_tap,
                                       struct behavior_parameter_metadata *param_metadata) {
    const struct behavior_hold_tap_config *cfg = hold_tap->config;
    struct behavior_hold_tap_data *data = hold_tap->data;
    int err;
    struct behavior_parameter_metadata child_meta;

    err = behavior_get_parameter_metadata(zmk_behavior_get_binding(cfg->hold_behavior_dev),
                                          &child_meta);
    if (err < 0) {
        LOG_WRN("Failed to get the hold behavior parameter: %d", err);
        return err;
    }

    if (child_meta.sets_len > 0) {
        data->set.param1_values = child_meta.sets[0].param1_values;
        data->set.param1_values_len = child_meta.sets[0].param1_values_len;
    }

    err = behavior_get_parameter_metadata(zmk_behavior_get_binding(cfg->tap_behavior_dev),
                                          &child_meta);
    if (err < 0) {
        LOG_WRN("Failed to get the tap behavior parameter: %d", err);
        return err;
    }

    if (child_meta.sets_len > 0) {
        data->set.param2_values = child_meta.sets[0].param1_values;
        data->set.param2_values_len = child_meta.sets[0].param1_values_len;
    }

    param_metadata->sets = &data->set;
    param_metadata->sets_len = 1;

    return 0;
}

#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)

static const struct behavior_driver_api behavior_hold_tap_driver_api = {
    .binding_pressed = on_hold_tap_binding_pressed,
    .binding_released = on_hold_tap_binding_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .get_parameter_metadata = hold_tap_parameter_metadata,
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
};

static int position_state_changed_listener(const zmk_event_t *eh) {
    struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);

    update_hold_status_for_retro_tap(ev->position);

    if (undecided_hold_tap == NULL) {
        LOG_DBG("%d bubble (no undecided hold_tap active)", ev->position);
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (rht_bitmap_test(undecided_hold_tap->params->ignore_positions, ev->position)) {
        LOG_DBG("%d bubble (position is in ignore list)", ev->position);
        return ZMK_EV_EVENT_BUBBLE;
    }

    // Store the position of pressed key for positional hold-tap purposes.
    if ((undecided_hold_tap->params->hold_trigger_on_release !=
         ev->state) // key has been pressed and hold_trigger_on_release is not set, or key
                    // has been released and hold_trigger_on_release is set
        && (undecided_hold_tap->position_of_first_other_key_pressed ==
            -1) // no other key has been pressed yet
    ) {
        undecided_hold_tap->position_of_first_other_key_pressed = ev->position;
    }

    if (undecided_hold_tap->position == ev->position) {
        if (ev->state) { // keydown
            LOG_ERR("hold-tap listener should be called before before most other listeners!");
            return ZMK_EV_EVENT_BUBBLE;
        } else { // keyup
            LOG_DBG("%d bubble undecided hold-tap keyrelease event", undecided_hold_tap->position);
            return ZMK_EV_EVENT_BUBBLE;
        }
    }

    // If these events were queued, the timer event may be queued too late or not at all.
    // We make a timer decision before the other key events are handled if the timer would
    // have run out.
    if (ev->timestamp >
        (undecided_hold_tap->timestamp + undecided_hold_tap->params->tapping_term_ms)) {
        decide_hold_tap(undecided_hold_tap, HT_TIMER_EVENT);
    }

    if (undecided_hold_tap == NULL) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (!ev->state && !have_captured_keydown_event(ev->position)) {
        // no keydown event has been captured, let it bubble.
        // we'll catch modifiers later in modifier_state_changed_listener
        LOG_DBG("%d bubbling %d %s event", undecided_hold_tap->position, ev->position,
                ev->state ? "down" : "up");
        return ZMK_EV_EVENT_BUBBLE;
    }

    LOG_DBG("%d capturing %d %s event", undecided_hold_tap->position, ev->position,
            ev->state ? "down" : "up");
    struct captured_event capture = {
        .tag = ET_POS_CHANGED,
        .data = {.position = copy_raised_zmk_position_state_changed(ev)},
    };
    capture_event(&capture);
    decide_hold_tap(undecided_hold_tap, ev->state ? HT_OTHER_KEY_DOWN : HT_OTHER_KEY_UP);
    return ZMK_EV_EVENT_CAPTURED;
}

static int keycode_state_changed_listener(const zmk_event_t *eh) {
    // we want to catch layer-up events too... how?
    struct zmk_keycode_state_changed *ev = as_zmk_keycode_state_changed(eh);

    if (ev->state && !is_mod(ev->usage_page, ev->keycode)) {
        store_last_tapped(ev->timestamp);
    }

    if (undecided_hold_tap == NULL) {
        // LOG_DBG("0x%02X bubble (no undecided hold_tap active)", ev->keycode);
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (!is_mod(ev->usage_page, ev->keycode)) {
        // LOG_DBG("0x%02X bubble (not a mod)", ev->keycode);
        return ZMK_EV_EVENT_BUBBLE;
    }

    // hold-while-undecided can produce a mod, but we don't want to capture it.
    if (undecided_hold_tap->params->hold_while_undecided &&
        undecided_hold_tap->status == STATUS_UNDECIDED) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    // only key-up events will bubble through position_state_changed_listener
    // if a undecided_hold_tap is active.
    LOG_DBG("%d capturing 0x%02X %s event", undecided_hold_tap->position, ev->keycode,
            ev->state ? "down" : "up");
    struct captured_event capture = {
        .tag = ET_CODE_CHANGED, .data = {.keycode = copy_raised_zmk_keycode_state_changed(ev)}};
    capture_event(&capture);
    return ZMK_EV_EVENT_CAPTURED;
}

static int behavior_runtime_hold_tap_listener(const zmk_event_t *eh) {
    if (as_zmk_position_state_changed(eh) != NULL) {
        return position_state_changed_listener(eh);
    } else if (as_zmk_keycode_state_changed(eh) != NULL) {
        return keycode_state_changed_listener(eh);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(behavior_runtime_hold_tap, behavior_runtime_hold_tap_listener);
ZMK_SUBSCRIPTION(behavior_runtime_hold_tap, zmk_position_state_changed);
// this should be modifiers_state_changed, but unfrotunately that's not implemented yet.
ZMK_SUBSCRIPTION(behavior_runtime_hold_tap, zmk_keycode_state_changed);

static void behavior_hold_tap_timer_work_handler(struct k_work *item) {
    struct k_work_delayable *d_work = k_work_delayable_from_work(item);
    struct active_hold_tap *hold_tap = CONTAINER_OF(d_work, struct active_hold_tap, work);

    if (hold_tap->work_is_cancelled) {
        clear_hold_tap(hold_tap);
    } else {
        decide_hold_tap(hold_tap, HT_TIMER_EVENT);
    }
}

/* ------------------------------------------------------------------------- */
/* Runtime parameters                                                         */
/* ------------------------------------------------------------------------- */

static void rht_positions_from_array(uint8_t *bitmap, const int32_t *positions, size_t len) {
    memset(bitmap, 0, RHT_POSITION_BITMAP_BYTES);
    for (size_t i = 0; i < len; i++) {
        rht_bitmap_set(bitmap, positions[i]);
    }
}

static void rht_load_defaults(const struct device *dev) {
    const struct behavior_hold_tap_config *cfg = dev->config;
    struct behavior_hold_tap_data *data = dev->data;
    struct rht_params *p = &data->params;

    p->tapping_term_ms = cfg->default_tapping_term_ms;
    p->quick_tap_ms = cfg->default_quick_tap_ms;
    p->require_prior_idle_ms = cfg->default_require_prior_idle_ms;
    p->flavor = cfg->default_flavor;
    p->hold_while_undecided = cfg->default_hold_while_undecided;
    p->hold_while_undecided_linger = cfg->default_hold_while_undecided_linger;
    p->retro_tap = cfg->default_retro_tap;
    p->hold_trigger_on_release = cfg->default_hold_trigger_on_release;
    p->hold_trigger_enabled = cfg->default_hold_trigger_key_positions_len > 0;
    rht_positions_from_array(p->hold_trigger_positions, cfg->default_hold_trigger_key_positions,
                             cfg->default_hold_trigger_key_positions_len);
    rht_positions_from_array(p->ignore_positions, cfg->default_ignore_key_positions,
                             cfg->default_ignore_key_positions_len);
}

#if IS_ENABLED(CONFIG_ZMK_RUNTIME_HOLD_TAP_SETTINGS)

/*
 * Parse a key position list such as "5, 6, 7" or "5-9,15-19 32" into a
 * bitmap. Separators are ',', ' ' and tabs; "a-b" is an inclusive range.
 * Unparseable tokens are skipped. Returns the number of positions/ranges
 * found (0 means "empty list").
 */
static int rht_parse_positions(const char *str, size_t len, uint8_t *bitmap) {
    int count = 0;
    size_t i = 0;

    memset(bitmap, 0, RHT_POSITION_BITMAP_BYTES);

    while (i < len && str[i] != '\0') {
        char c = str[i];
        if (c < '0' || c > '9') {
            i++;
            continue;
        }

        int32_t start = 0;
        while (i < len && str[i] >= '0' && str[i] <= '9') {
            if (start < 100000) {
                start = start * 10 + (str[i] - '0');
            }
            i++;
        }

        int32_t end = start;
        size_t j = i;
        while (j < len && str[j] == ' ') {
            j++;
        }
        if (j < len && str[j] == '-') {
            j++;
            while (j < len && str[j] == ' ') {
                j++;
            }
            if (j < len && str[j] >= '0' && str[j] <= '9') {
                end = 0;
                while (j < len && str[j] >= '0' && str[j] <= '9') {
                    if (end < 100000) {
                        end = end * 10 + (str[j] - '0');
                    }
                    j++;
                }
                i = j;
            }
        }

        if (end < start) {
            int32_t tmp = start;
            start = end;
            end = tmp;
        }
        for (int32_t pos = start; pos <= end && pos < ZMK_KEYMAP_LEN; pos++) {
            rht_bitmap_set(bitmap, pos);
        }
        count++;
    }

    return count;
}

static void rht_read_int(const struct zmk_custom_setting *setting, int32_t *out, int32_t min,
                         int32_t max) {
    int32_t value;
    if (zmk_custom_setting_get_int32(setting, &value) == 0 && value >= min && value <= max) {
        *out = value;
    }
}

static void rht_read_bool(const struct zmk_custom_setting *setting, bool *out) {
    bool value;
    if (zmk_custom_setting_get_bool(setting, &value) == 0) {
        *out = value;
    }
}

static void rht_read_positions(const struct zmk_custom_setting *setting, uint8_t *bitmap,
                               bool *enabled) {
    char buf[CONFIG_ZMK_CUSTOM_SETTINGS_VALUE_MAX_SIZE + 1];
    size_t size = 0;
    enum zmk_custom_setting_value_type type;

    if (zmk_custom_setting_read_into(setting, buf, sizeof(buf) - 1, &size, &type) < 0 ||
        type != ZMK_CUSTOM_SETTING_VALUE_TYPE_STRING) {
        return;
    }
    buf[MIN(size, sizeof(buf) - 1)] = '\0';

    int count = rht_parse_positions(buf, size, bitmap);
    if (enabled) {
        *enabled = count > 0;
    }
}

static void rht_apply_settings(const struct device *dev) {
    const struct behavior_hold_tap_config *cfg = dev->config;
    struct behavior_hold_tap_data *data = dev->data;
    const struct rht_instance_settings *s = cfg->settings;
    struct rht_params *p = &data->params;
    int32_t flavor = p->flavor;

    rht_read_int(s->flavor, &flavor, 0, RHT_FLAVOR_COUNT - 1);
    p->flavor = (enum flavor)flavor;
    rht_read_int(s->tapping_term_ms, &p->tapping_term_ms, 1, INT16_MAX);
    rht_read_int(s->quick_tap_ms, &p->quick_tap_ms, -1, INT16_MAX);
    rht_read_int(s->require_prior_idle_ms, &p->require_prior_idle_ms, -1, INT16_MAX);
    rht_read_bool(s->retro_tap, &p->retro_tap);
    rht_read_bool(s->hold_trigger_on_release, &p->hold_trigger_on_release);
    rht_read_bool(s->hold_while_undecided, &p->hold_while_undecided);
    rht_read_bool(s->hold_while_undecided_linger, &p->hold_while_undecided_linger);
    rht_read_positions(s->hold_trigger_key_positions, p->hold_trigger_positions,
                       &p->hold_trigger_enabled);
    rht_read_positions(s->ignore_key_positions, p->ignore_positions, NULL);

    LOG_DBG("%s: flavor=%s term=%d quick=%d idle=%d retro=%d htor=%d hwu=%d/%d trig=%d",
            dev->name, flavor_str(p->flavor), p->tapping_term_ms, p->quick_tap_ms,
            p->require_prior_idle_ms, p->retro_tap, p->hold_trigger_on_release,
            p->hold_while_undecided, p->hold_while_undecided_linger, p->hold_trigger_enabled);
}

#endif // IS_ENABLED(CONFIG_ZMK_RUNTIME_HOLD_TAP_SETTINGS)

static int behavior_hold_tap_init(const struct device *dev) {
    static bool init_first_run = true;

    if (init_first_run) {
        for (int i = 0; i < ZMK_BHV_HOLD_TAP_MAX_HELD; i++) {
            k_work_init_delayable(&active_hold_taps[i].work, behavior_hold_tap_timer_work_handler);
            active_hold_taps[i].position = ZMK_BHV_HOLD_TAP_POSITION_NOT_USED;
        }
    }
    init_first_run = false;

    rht_load_defaults(dev);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Custom settings registration                                               */
/* ------------------------------------------------------------------------- */

#if IS_ENABLED(CONFIG_ZMK_RUNTIME_HOLD_TAP_SETTINGS)

/*
 * Custom subsystem id. It must match a registered Studio custom RPC subsystem
 * identifier, otherwise custom-settings' ListSettings drops the entries (see
 * setting_to_proto in zmk-feature-custom-settings). Kept short because the
 * persisted name is "custom_settings/<id>/<key>" and Zephyr limits settings
 * names to SETTINGS_MAX_NAME_LEN (64) bytes.
 */
#define RHT_SUBSYSTEM_ID "rt_holdtap"

#if IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)
static struct zmk_rpc_custom_subsystem_meta rt_holdtap_meta = {
    ZMK_RPC_CUSTOM_SUBSYSTEM_UI_URLS("https://github.com/lionexile-cpu/zmk-feature-runtime-holdtap"),
    .security = ZMK_STUDIO_RPC_HANDLER_UNSECURED,
};

/*
 * The subsystem exists only so that the generic custom-settings RPC can
 * resolve RHT_SUBSYSTEM_ID; it has no RPC of its own. Values are read and
 * written through the cormoran_custom_settings subsystem.
 */
ZMK_RPC_CUSTOM_SUBSYSTEM(rt_holdtap, &rt_holdtap_meta, rt_holdtap_rpc_handle_request);

static bool rt_holdtap_rpc_handle_request(const zmk_custom_CallRequest *req,
                                          pb_callback_t *encode_response) {
    ARG_UNUSED(req);
    ARG_UNUSED(encode_response);
    return false;
}
#endif // IS_ENABLED(CONFIG_ZMK_STUDIO_RPC)

static const struct zmk_custom_setting_value rht_flavor_option_values[RHT_FLAVOR_COUNT] = {
    {.type = ZMK_CUSTOM_SETTING_VALUE_TYPE_INT32, .int32_value = FLAVOR_HOLD_PREFERRED},
    {.type = ZMK_CUSTOM_SETTING_VALUE_TYPE_INT32, .int32_value = FLAVOR_BALANCED},
    {.type = ZMK_CUSTOM_SETTING_VALUE_TYPE_INT32, .int32_value = FLAVOR_TAP_PREFERRED},
    {.type = ZMK_CUSTOM_SETTING_VALUE_TYPE_INT32, .int32_value = FLAVOR_TAP_UNLESS_INTERRUPTED},
};

static const char *const rht_flavor_option_labels[RHT_FLAVOR_COUNT] = {
    "hold-preferred",
    "balanced",
    "tap-preferred",
    "tap-unless-interrupted",
};

#define RHT_FLAVOR_CONSTRAINT                                                                      \
    ((struct zmk_custom_setting_constraint){                                                       \
        .type = ZMK_CUSTOM_SETTING_CONSTRAINT_OPTIONS,                                             \
        .options = {.values = rht_flavor_option_values,                                            \
                    .labels = rht_flavor_option_labels,                                            \
                    .count = RHT_FLAVOR_COUNT}})

// Instance label used as the key suffix: runtime-settings-label, else
// display-name, else the node name.
#define RHT_LABEL(n)                                                                               \
    DT_INST_PROP_OR(n, runtime_settings_label,                                                     \
                    DT_INST_PROP_OR(n, display_name, DT_NODE_FULL_NAME(DT_DRV_INST(n))))

#define RHT_KEY(n, field) field "@" RHT_LABEL(n)

// Longest field name; every key of an instance must fit both the key limit
// and the settings name limit.
#define RHT_LONGEST_FIELD "hold_while_undecided"

#define RHT_STRINGIFY_VA(...) RHT_STRINGIFY_VA_(__VA_ARGS__)
#define RHT_STRINGIFY_VA_(...) #__VA_ARGS__

#define RHT_POSITIONS_LIST_STRING(n, prop) \
    RHT_STRINGIFY_VA(DT_INST_FOREACH_PROP_ELEM_SEP(n, prop, DT_PROP_BY_IDX, (, )))

// Default text of a positions setting: `<prop>-text` (e.g. "0-4, 10-14") when
// the node has it, so long lists can be written compactly with ranges;
// otherwise the array itself, stringified.
#define RHT_POSITIONS_DEFAULT_STRING(n, prop) \
    COND_CODE_1(DT_INST_NODE_HAS_PROP(n, prop##_text), (DT_INST_PROP(n, prop##_text)), \
                (RHT_POSITIONS_LIST_STRING(n, prop)))

#define RHT_DEFINE_INT(n, name, field, default_value, min, max)                                    \
    ZMK_CUSTOM_SETTING_DEFINE_WITH_CONSTRAINTS(                                                    \
        rht_setting_##name##_##n, RHT_SUBSYSTEM_ID, RHT_KEY(n, field),                             \
        ZMK_CUSTOM_SETTING_VALUE_TYPE_INT32, ZMK_CUSTOM_SETTING_VALUE_INT32(default_value),        \
        ZMK_CUSTOM_SETTING_CONFIDENTIALITY_RPC_PUBLIC, ZMK_CUSTOM_SETTING_PERMISSION_UNSECURE,     \
        ZMK_CUSTOM_SETTING_PERMISSION_UNSECURE, ZMK_CUSTOM_SETTING_RANGE_INT32(min, max))

#define RHT_DEFINE_BOOL(n, name, field, default_value)                                             \
    ZMK_CUSTOM_SETTING_DEFINE(rht_setting_##name##_##n, RHT_SUBSYSTEM_ID, RHT_KEY(n, field),       \
                              ZMK_CUSTOM_SETTING_VALUE_TYPE_BOOL,                                  \
                              ZMK_CUSTOM_SETTING_VALUE_BOOL(default_value),                        \
                              ZMK_CUSTOM_SETTING_CONFIDENTIALITY_RPC_PUBLIC,                       \
                              ZMK_CUSTOM_SETTING_PERMISSION_UNSECURE,                              \
                              ZMK_CUSTOM_SETTING_PERMISSION_UNSECURE,                              \
                              ZMK_CUSTOM_SETTING_NO_CONSTRAINT)

#define RHT_DEFINE_POSITIONS(n, name, field, prop)                                                 \
    BUILD_ASSERT(sizeof(RHT_POSITIONS_DEFAULT_STRING(n, prop)) <=                                  \
                     CONFIG_ZMK_CUSTOM_SETTINGS_VALUE_MAX_SIZE,                                    \
                 "zmk-feature-runtime-holdtap: default key position list of " RHT_LABEL(n)         \
                 " does not fit CONFIG_ZMK_CUSTOM_SETTINGS_VALUE_MAX_SIZE");                       \
    ZMK_CUSTOM_SETTING_DEFINE(rht_setting_##name##_##n, RHT_SUBSYSTEM_ID, RHT_KEY(n, field),       \
                              ZMK_CUSTOM_SETTING_VALUE_TYPE_STRING,                                \
                              ZMK_CUSTOM_SETTING_VALUE_STRING(RHT_POSITIONS_DEFAULT_STRING(n, prop)), \
                              ZMK_CUSTOM_SETTING_CONFIDENTIALITY_RPC_PUBLIC,                       \
                              ZMK_CUSTOM_SETTING_PERMISSION_UNSECURE,                              \
                              ZMK_CUSTOM_SETTING_PERMISSION_UNSECURE,                              \
                              ZMK_CUSTOM_SETTING_NO_CONSTRAINT)

#define RHT_TIME_MAX 10000

#define RHT_SETTINGS_INST(n)                                                                       \
    BUILD_ASSERT(sizeof(RHT_KEY(n, RHT_LONGEST_FIELD)) <= CONFIG_ZMK_CUSTOM_SETTINGS_KEY_MAX_LEN, \
                 "zmk-feature-runtime-holdtap: label \"" RHT_LABEL(n)                              \
                 "\" is too long for a custom-settings key; set a shorter "                        \
                 "runtime-settings-label on this hold-tap");                                       \
    BUILD_ASSERT(sizeof("custom_settings/" RHT_SUBSYSTEM_ID "/" RHT_KEY(n, RHT_LONGEST_FIELD)) <=  \
                     SETTINGS_MAX_NAME_LEN,                                                        \
                 "zmk-feature-runtime-holdtap: label \"" RHT_LABEL(n)                              \
                 "\" is too long for a settings name (max 15 chars); set a shorter "               \
                 "runtime-settings-label on this hold-tap");                                       \
    ZMK_CUSTOM_SETTING_DEFINE_WITH_CONSTRAINTS(                                                    \
        rht_setting_flavor_##n, RHT_SUBSYSTEM_ID, RHT_KEY(n, "flavor"),                            \
        ZMK_CUSTOM_SETTING_VALUE_TYPE_INT32,                                                       \
        ZMK_CUSTOM_SETTING_VALUE_INT32(DT_ENUM_IDX(DT_DRV_INST(n), flavor)),                       \
        ZMK_CUSTOM_SETTING_CONFIDENTIALITY_RPC_PUBLIC, ZMK_CUSTOM_SETTING_PERMISSION_UNSECURE,     \
        ZMK_CUSTOM_SETTING_PERMISSION_UNSECURE, RHT_FLAVOR_CONSTRAINT);                            \
    RHT_DEFINE_INT(n, tapping_term_ms, "tapping_term_ms", RHT_DT_TAPPING_TERM_MS(n), 1,            \
                   RHT_TIME_MAX);                                                                  \
    RHT_DEFINE_INT(n, quick_tap_ms, "quick_tap_ms", RHT_DT_QUICK_TAP_MS(n), -1, RHT_TIME_MAX);     \
    RHT_DEFINE_INT(n, require_prior_idle_ms, "prior_idle_ms", RHT_DT_REQUIRE_PRIOR_IDLE_MS(n), -1, \
                   RHT_TIME_MAX);                                                                  \
    RHT_DEFINE_BOOL(n, retro_tap, "retro_tap", DT_INST_PROP(n, retro_tap));                        \
    RHT_DEFINE_BOOL(n, hold_trigger_on_release, "trigger_on_release",                              \
                    DT_INST_PROP(n, hold_trigger_on_release));                                     \
    RHT_DEFINE_BOOL(n, hold_while_undecided, "hold_while_undecided",                               \
                    DT_INST_PROP(n, hold_while_undecided));                                        \
    RHT_DEFINE_BOOL(n, hold_while_undecided_linger, "undecided_linger",                            \
                    DT_INST_PROP(n, hold_while_undecided_linger));                                 \
    RHT_DEFINE_POSITIONS(n, hold_trigger_key_positions, "trigger_positions",                       \
                         hold_trigger_key_positions);                                              \
    RHT_DEFINE_POSITIONS(n, ignore_key_positions, "ignore_positions", ignore_key_positions);       \
    static const struct rht_instance_settings rht_instance_settings_##n = {                        \
        .flavor = &rht_setting_flavor_##n,                                                         \
        .tapping_term_ms = &rht_setting_tapping_term_ms_##n,                                       \
        .quick_tap_ms = &rht_setting_quick_tap_ms_##n,                                             \
        .require_prior_idle_ms = &rht_setting_require_prior_idle_ms_##n,                           \
        .retro_tap = &rht_setting_retro_tap_##n,                                                   \
        .hold_trigger_on_release = &rht_setting_hold_trigger_on_release_##n,                       \
        .hold_while_undecided = &rht_setting_hold_while_undecided_##n,                             \
        .hold_while_undecided_linger = &rht_setting_hold_while_undecided_linger_##n,               \
        .hold_trigger_key_positions = &rht_setting_hold_trigger_key_positions_##n,                 \
        .ignore_key_positions = &rht_setting_ignore_key_positions_##n,                             \
    };

#define RHT_CONFIG_SETTINGS(n) .settings = &rht_instance_settings_##n,

#else // !IS_ENABLED(CONFIG_ZMK_RUNTIME_HOLD_TAP_SETTINGS)

#define RHT_SETTINGS_INST(n)
#define RHT_CONFIG_SETTINGS(n)

#endif // IS_ENABLED(CONFIG_ZMK_RUNTIME_HOLD_TAP_SETTINGS)

/* ------------------------------------------------------------------------- */
/* Instances                                                                  */
/* ------------------------------------------------------------------------- */

#define RHT_DT_TAPPING_TERM_MS(n) DT_INST_PROP(n, tapping_term_ms)
#define RHT_DT_QUICK_TAP_MS(n) DT_INST_PROP(n, quick_tap_ms)
#define RHT_DT_REQUIRE_PRIOR_IDLE_MS(n)                                                            \
    (DT_INST_PROP(n, global_quick_tap) ? DT_INST_PROP(n, quick_tap_ms)                             \
                                       : DT_INST_PROP(n, require_prior_idle_ms))

#define KP_INST(n)                                                                                 \
    static const int32_t                                                                           \
        hold_trigger_key_positions_##n[DT_INST_PROP_LEN(n, hold_trigger_key_positions)] =          \
            DT_INST_PROP(n, hold_trigger_key_positions);                                           \
    static const int32_t ignore_key_positions_##n[DT_INST_PROP_LEN(n, ignore_key_positions)] =     \
        DT_INST_PROP(n, ignore_key_positions);                                                     \
    RHT_SETTINGS_INST(n)                                                                           \
    static const struct behavior_hold_tap_config behavior_hold_tap_config_##n = {                  \
        .hold_behavior_dev = DEVICE_DT_NAME(DT_INST_PHANDLE_BY_IDX(n, bindings, 0)),               \
        .tap_behavior_dev = DEVICE_DT_NAME(DT_INST_PHANDLE_BY_IDX(n, bindings, 1)),                \
        .default_tapping_term_ms = RHT_DT_TAPPING_TERM_MS(n),                                      \
        .default_quick_tap_ms = RHT_DT_QUICK_TAP_MS(n),                                            \
        .default_require_prior_idle_ms = RHT_DT_REQUIRE_PRIOR_IDLE_MS(n),                          \
        .default_flavor = DT_ENUM_IDX(DT_DRV_INST(n), flavor),                                     \
        .default_hold_while_undecided = DT_INST_PROP(n, hold_while_undecided),                     \
        .default_hold_while_undecided_linger = DT_INST_PROP(n, hold_while_undecided_linger),       \
        .default_retro_tap = DT_INST_PROP(n, retro_tap),                                           \
        .pointer_hold_threshold = DT_INST_PROP_OR(n, hold_on_pointer_move, 0),                       \
        .default_hold_trigger_on_release = DT_INST_PROP(n, hold_trigger_on_release),               \
        .default_hold_trigger_key_positions = hold_trigger_key_positions_##n,                      \
        .default_hold_trigger_key_positions_len =                                                  \
            DT_INST_PROP_LEN(n, hold_trigger_key_positions),                                       \
        .default_ignore_key_positions = ignore_key_positions_##n,                                  \
        .default_ignore_key_positions_len = DT_INST_PROP_LEN(n, ignore_key_positions),             \
        RHT_CONFIG_SETTINGS(n)};                                                                   \
    static struct behavior_hold_tap_data behavior_hold_tap_data_##n = {};                          \
    BEHAVIOR_DT_INST_DEFINE(n, behavior_hold_tap_init, NULL, &behavior_hold_tap_data_##n,          \
                            &behavior_hold_tap_config_##n, POST_KERNEL,                            \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &behavior_hold_tap_driver_api);

DT_INST_FOREACH_STATUS_OKAY(KP_INST)

/* ------------------------------------------------------------------------- */
/* Apply persisted / edited values                                            */
/* ------------------------------------------------------------------------- */

#if IS_ENABLED(CONFIG_ZMK_RUNTIME_HOLD_TAP_SETTINGS)

#define RHT_DEVICE_ADDR(n) DEVICE_DT_INST_GET(n),

static const struct device *const rht_devices[] = {DT_INST_FOREACH_STATUS_OKAY(RHT_DEVICE_ADDR)};

static void rht_apply_all(void) {
    for (size_t i = 0; i < ARRAY_SIZE(rht_devices); i++) {
        rht_apply_settings(rht_devices[i]);
    }
}

/*
 * custom-settings raises zmk_custom_settings_initialized once after the boot
 * settings_load(), i.e. once persisted values are readable, and
 * zmk_custom_setting_changed on every write / save / discard / reset. Both
 * re-read the effective values of all instances (cheap: a few settings each),
 * so a value edited in DYA Studio takes effect immediately and "Reset" brings
 * back the devicetree defaults.
 */
static int rht_settings_listener(const zmk_event_t *eh) {
    if (as_zmk_custom_settings_initialized(eh) != NULL) {
        rht_apply_all();
        return ZMK_EV_EVENT_BUBBLE;
    }

    const struct zmk_custom_setting_changed *changed = as_zmk_custom_setting_changed(eh);
    if (changed != NULL && changed->setting != NULL &&
        changed->setting->custom_subsystem_id != NULL &&
        strcmp(changed->setting->custom_subsystem_id, RHT_SUBSYSTEM_ID) == 0) {
        rht_apply_all();
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(runtime_hold_tap_settings, rht_settings_listener);
ZMK_SUBSCRIPTION(runtime_hold_tap_settings, zmk_custom_settings_initialized);
ZMK_SUBSCRIPTION(runtime_hold_tap_settings, zmk_custom_setting_changed);

#endif // IS_ENABLED(CONFIG_ZMK_RUNTIME_HOLD_TAP_SETTINGS)

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
