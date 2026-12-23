/* Exercise the production privilege boundary, including post-syscall failures. */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "sm_shellcore_offsets.h"

#define SCE_AUTHID_DEBUGGER UINT64_C(0x4800000000010003)
#define ORIGINAL_AUTHID UINT64_C(0x4800000000000006)
static uint64_t authid;
static uint8_t caps[16];
static unsigned auth_writes, cap_writes, calls, logs;
static bool fail_setup, fail_restore, fail_call;
static bool devkit, testkit;

int sm_test_stat(const char *path, struct stat *st) {
  bool present;
  if (strcmp(path, "/system/priv/lib/libSceDeci5Dtracep.sprx") == 0)
    present = devkit;
  else {
    assert(strcmp(path, "/system/priv/lib/libSceDeci5Ttyp.sprx") == 0);
    present = testkit;
  }
  if (!present) {
    errno = ENOENT;
    return -1;
  }
  memset(st, 0, sizeof(*st));
  st->st_mode = S_IFREG | 0644;
  return 0;
}

static void test_kit_profiles(void) {
  const uint32_t firmware = 0x13600001u;
  assert(sm_shellcore_detect_kit() == SM_SHELLCORE_KIT_RETAIL);
  const sm_shellcore_firmware_offsets_t *profile =
      sm_shellcore_offsets_for_firmware(firmware, sm_shellcore_detect_kit());
  assert(profile && profile->firmware == 0x1360u);
  assert(profile->kit == SM_SHELLCORE_KIT_RETAIL);
  profile = sm_shellcore_offsets_for_firmware(0x14000000u,
                                              sm_shellcore_detect_kit());
  assert(profile && profile->targets[SM_SHELLCORE_TARGET_LAUNCH_APP].offset == 0x68ad10u);
  profile = sm_shellcore_offsets_for_firmware(0x14420000u,
                                              sm_shellcore_detect_kit());
  assert(profile && profile->targets[SM_SHELLCORE_TARGET_LAUNCH_APP].offset == 0x68ada0u);
  assert(!sm_shellcore_offsets_for_firmware(0, sm_shellcore_detect_kit()));
  profile = sm_shellcore_offsets_for_firmware(0x14100003u,
                                              sm_shellcore_detect_kit());
  assert(profile && profile->kit == SM_SHELLCORE_KIT_RETAIL);

  devkit = true;
  assert(sm_shellcore_detect_kit() == SM_SHELLCORE_KIT_DEVKIT);
  profile = sm_shellcore_offsets_for_firmware(firmware, sm_shellcore_detect_kit());
  assert(profile && profile->kit == SM_SHELLCORE_KIT_DEVKIT);
  assert(profile->targets[SM_SHELLCORE_TARGET_LAUNCH_APP].offset == 0x6aa2c0u);

  testkit = true;
  assert(sm_shellcore_detect_kit() == SM_SHELLCORE_KIT_DEVKIT);
  devkit = false;
  assert(sm_shellcore_detect_kit() == SM_SHELLCORE_KIT_TESTKIT);
  profile = sm_shellcore_offsets_for_firmware(firmware, sm_shellcore_detect_kit());
  assert(profile && profile->kit == SM_SHELLCORE_KIT_TESTKIT);
  assert(profile->targets[SM_SHELLCORE_TARGET_LAUNCH_APP].offset == 0x6a86f0u);
  profile = sm_shellcore_offsets_for_firmware(0x04000000u,
                                              sm_shellcore_detect_kit());
  assert(profile && profile->kit == SM_SHELLCORE_KIT_TESTKIT);
  assert(profile->targets[SM_SHELLCORE_TARGET_LAUNCH_APP].offset == 0x43b540u);
  profile = sm_shellcore_offsets_for_firmware(0x14000039u,
                                              sm_shellcore_detect_kit());
  assert(profile && profile->kit == SM_SHELLCORE_KIT_TESTKIT);
  assert(profile->targets[SM_SHELLCORE_TARGET_LAUNCH_APP].offset == 0x68ad10u);
  profile = sm_shellcore_offsets_for_firmware(0x10000000u,
                                              sm_shellcore_detect_kit());
  assert(profile && profile->kit == SM_SHELLCORE_KIT_TESTKIT);
  assert(profile->targets[SM_SHELLCORE_TARGET_INSTALL_ALL].offset == 0x17f69b0u);
  profile = sm_shellcore_offsets_for_firmware(0x12000000u,
                                              sm_shellcore_detect_kit());
  assert(profile && profile->kit == SM_SHELLCORE_KIT_TESTKIT);
  assert(profile->targets[SM_SHELLCORE_TARGET_LAUNCH_APP].offset == 0x661a50u);
  profile = sm_shellcore_offsets_for_firmware(0x14100003u,
                                              sm_shellcore_detect_kit());
  assert(profile && profile->kit == SM_SHELLCORE_KIT_TESTKIT);
  assert(profile->firmware == 0x1410u);
  assert(profile->targets[SM_SHELLCORE_TARGET_LAUNCH_APP].offset == 0x68ad10u);
  assert(profile->targets[SM_SHELLCORE_TARGET_SANDBOX_READY].offset == 0x6d8477u);
  assert(profile->targets[SM_SHELLCORE_TARGET_INSTALL_TITLE_DIR].offset == 0x31cf30u);
  assert(profile->targets[SM_SHELLCORE_TARGET_INSTALL_ALL].offset == 0x31a1a0u);

  testkit = false;
  assert(sm_shellcore_detect_kit() == SM_SHELLCORE_KIT_RETAIL);
  assert(!sm_shellcore_offsets_for_firmware(firmware, SM_SHELLCORE_KIT_UNKNOWN));
}

static uint64_t kernel_get_ucred_authid(pid_t pid) { assert(pid == getpid()); return authid; }
static int kernel_get_ucred_caps(pid_t pid, uint8_t *out) {
  assert(pid == getpid()); memcpy(out, caps, sizeof(caps)); return 0;
}
static int kernel_set_ucred_authid(pid_t pid, uint64_t value) {
  assert(pid == getpid()); auth_writes++;
  errno = EIO; // restoration must not overwrite a ptrace failure's errno
  if ((fail_setup && value == SCE_AUTHID_DEBUGGER) ||
      (fail_restore && value == ORIGINAL_AUTHID)) return -1;
  authid = value; return 0;
}
static int kernel_set_ucred_caps(pid_t pid, const uint8_t *value) {
  assert(pid == getpid()); cap_writes++;
  memcpy(caps, value, sizeof(caps)); errno = EIO; return 0;
}
static int ptrace(int request, pid_t pid, caddr_t address, int data) {
  assert(request == 123 && pid == 456 && address == NULL && data == 0);
  assert(authid == SCE_AUTHID_DEBUGGER);
  for (size_t i = 0; i < sizeof(caps); ++i) assert(caps[i] == 255);
  calls++;
  if (fail_call) { errno = EBUSY; return -1; }
  return 0;
}
static void log_debug(const char *format, ...) { assert(format); logs++; }
#include "remote_ptrace.inc"

static void reset(void) {
  authid = ORIGINAL_AUTHID;
  memset(caps, 255, sizeof(caps));
  auth_writes = cap_writes = calls = logs = 0;
  fail_setup = fail_restore = fail_call = false;
}
int main(void) {
  test_kit_profiles();
  reset();
  assert(privileged_ptrace(123, 456, NULL, 0) == 0);
  assert(authid == ORIGINAL_AUTHID && auth_writes == 2 && !cap_writes && calls == 1);
  reset();
  authid = SCE_AUTHID_DEBUGGER;
  assert(privileged_ptrace(123, 456, NULL, 0) == 0);
  assert(!auth_writes && !cap_writes && calls == 1);
  reset();
  memset(caps, 0, sizeof(caps));
  assert(privileged_ptrace(123, 456, NULL, 0) == 0);
  assert(cap_writes == 2 && auth_writes == 2 && calls == 1);
  for (size_t i = 0; i < sizeof(caps); ++i) assert(caps[i] == 0);
  reset();
  fail_setup = true;
  assert(privileged_ptrace(123, 456, NULL, 0) == -1 && !calls);
  assert(authid == ORIGINAL_AUTHID && !cap_writes);
  reset();
  fail_restore = true;
  assert(privileged_ptrace(123, 456, NULL, 0) == 0);
  assert(calls == 1 && logs == 1); // successful ptrace must remain successful
  reset();
  fail_call = true;
  assert(privileged_ptrace(123, 456, NULL, 0) == -1 && errno == EBUSY);
  assert(authid == ORIGINAL_AUTHID && calls == 1 && !logs);
  puts("ShellCore ptrace: actual operation result, errno, restoration failures and skipped redundant credential writes passed");
  return 0;
}
