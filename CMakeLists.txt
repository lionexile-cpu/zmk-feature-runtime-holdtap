# SPDX-License-Identifier: MIT
#
# Runtime-configurable hold-tap driver.
#
# The source is added to the `app` target (like other ZMK feature modules) so
# that its event listener is registered before ZMK's keymap/combo listeners,
# mirroring the position the stock behavior_hold_tap.c listener has.

if(CONFIG_ZMK_RUNTIME_HOLD_TAP)
    target_sources(app PRIVATE src/behaviors/behavior_runtime_hold_tap.c)
endif()
