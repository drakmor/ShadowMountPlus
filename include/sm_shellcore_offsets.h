#ifndef SM_SHELLCORE_OFFSETS_H
#define SM_SHELLCORE_OFFSETS_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
  // The existing generated profiles are Retail and omit the kit field.
  SM_SHELLCORE_KIT_RETAIL = 0,
  SM_SHELLCORE_KIT_DEVKIT,
  SM_SHELLCORE_KIT_TESTKIT,
  SM_SHELLCORE_KIT_UNKNOWN
} sm_shellcore_kit_t;

typedef enum {
  SM_SHELLCORE_TARGET_LAUNCH_APP = 0,
  SM_SHELLCORE_TARGET_SANDBOX_READY,
  SM_SHELLCORE_TARGET_INSTALL_TITLE_DIR,
  SM_SHELLCORE_TARGET_INSTALL_ALL,
  SM_SHELLCORE_TARGET_COUNT
} sm_shellcore_target_t;

typedef struct {
  uintptr_t offset;
  uint8_t patch_size;
} sm_shellcore_target_offset_t;

typedef struct {
  uint16_t firmware;
  sm_shellcore_kit_t kit;
  const char *name;
  uintptr_t bridge_cave_offset;
  size_t bridge_cave_size;
  uintptr_t sandbox_call_target_offset;
  sm_shellcore_target_offset_t targets[SM_SHELLCORE_TARGET_COUNT];
} sm_shellcore_firmware_offsets_t;

sm_shellcore_kit_t sm_shellcore_detect_kit(void);
const char *sm_shellcore_kit_name(sm_shellcore_kit_t kit);
const sm_shellcore_firmware_offsets_t *
sm_shellcore_offsets_for_firmware(uint32_t raw_firmware, sm_shellcore_kit_t kit);
const char *sm_shellcore_target_name(sm_shellcore_target_t target);

#endif
