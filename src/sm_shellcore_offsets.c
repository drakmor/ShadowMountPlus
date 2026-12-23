#include "sm_shellcore_offsets.h"

#include <stddef.h>
#include <sys/stat.h>

static const sm_shellcore_firmware_offsets_t g_shellcore_offsets[] = {
#include "sm_shellcore_offsets.inc"
};

sm_shellcore_kit_t sm_shellcore_detect_kit(void) {
  // Match kstuff-ng's get_kit_type(): DevKit takes priority when both
  // development libraries exist. These files identify the installed system.
  struct stat st;
  if (stat("/system/priv/lib/libSceDeci5Dtracep.sprx", &st) == 0)
    return SM_SHELLCORE_KIT_DEVKIT;
  if (stat("/system/priv/lib/libSceDeci5Ttyp.sprx", &st) == 0)
    return SM_SHELLCORE_KIT_TESTKIT;
  return SM_SHELLCORE_KIT_RETAIL;
}

const char *sm_shellcore_kit_name(sm_shellcore_kit_t kit) {
  switch (kit) {
  case SM_SHELLCORE_KIT_RETAIL:
    return "Retail";
  case SM_SHELLCORE_KIT_DEVKIT:
    return "DevKit";
  case SM_SHELLCORE_KIT_TESTKIT:
    return "TestKit";
  default:
    return "unknown";
  }
}

const sm_shellcore_firmware_offsets_t *
sm_shellcore_offsets_for_firmware(uint32_t raw_firmware, sm_shellcore_kit_t kit) {
  uint16_t firmware = (uint16_t)((raw_firmware >> 16) & 0xffffu);
  for (size_t i = 0;
       i < sizeof(g_shellcore_offsets) / sizeof(g_shellcore_offsets[0]); ++i) {
    if (g_shellcore_offsets[i].firmware == firmware &&
        g_shellcore_offsets[i].kit == kit)
      return &g_shellcore_offsets[i];
  }
  return NULL;
}

const char *sm_shellcore_target_name(sm_shellcore_target_t target) {
  switch (target) {
  case SM_SHELLCORE_TARGET_LAUNCH_APP:
    return "launchApp";
  case SM_SHELLCORE_TARGET_SANDBOX_READY:
    return "sceApplicationSpawn2 call";
  case SM_SHELLCORE_TARGET_INSTALL_TITLE_DIR:
    return "AppInstallTitleDirMain";
  case SM_SHELLCORE_TARGET_INSTALL_ALL:
    return "AppInstallAll";
  default:
    return "unknown";
  }
}
