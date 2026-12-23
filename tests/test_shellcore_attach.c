#include "host_platform.h"
#include <sys/wait.h>

#define PT_ATTACH 1
#define PT_DETACH 2
static unsigned attaches, detaches, waits, delays, failures_left;
static int attach_error, wait_error;
static bool stopped, detach_failure;
static char messages[2048];

static int privileged_ptrace(int request, pid_t pid, void *address, int data) {
  assert(pid == 456 && !address && !data);
  if (request == PT_ATTACH) {
    ++attaches;
    if (failures_left) {
      --failures_left;
      errno = attach_error;
      return -1;
    }
    return 0;
  }
  assert(request == PT_DETACH);
  ++detaches;
  errno = EPERM;
  return detach_failure ? -1 : 0;
}

static pid_t mock_waitpid(pid_t pid, int *status, int options) {
  assert(pid == 456 && !options);
  ++waits;
  if (wait_error) {
    errno = wait_error;
    if (wait_error == EINTR) wait_error = 0;
    return -1;
  }
  *status = stopped ? (SIGSTOP << 8) | 0x7f : 0;
  return pid;
}

static int sceKernelUsleep(unsigned delay) {
  assert(delay == 200000u);
  ++delays;
  errno = EIO;
  return 0;
}

static void log_debug(const char *format, ...) {
  va_list args;
  va_start(args, format);
  size_t used = strlen(messages);
  vsnprintf(messages + used, sizeof(messages) - used, format, args);
  va_end(args);
  errno = ERANGE; // Diagnostics must not replace the connection's error.
}

#define waitpid mock_waitpid
#include "remote_attach.inc"
#undef waitpid

static void reset(void) {
  attaches = detaches = waits = delays = failures_left = 0;
  attach_error = EBUSY;
  wait_error = 0;
  stopped = true;
  detach_failure = false;
  messages[0] = 0;
}

int main(void) {
  reset();
  assert(sm_remote_process_attach(456));
  assert(attaches == 1 && waits == 1 && !delays && !detaches);
  assert(!messages[0]);

  reset();
  failures_left = 2;
  assert(sm_remote_process_attach(456));
  assert(attaches == 3 && delays == 2 && waits == 1 && !detaches);
  assert(strstr(messages, "attempt=1/5 errno=") && strstr(messages, "attempt=3/5"));

  reset();
  failures_left = 5;
  assert(!sm_remote_process_attach(456) && errno == EBUSY);
  assert(attaches == 5 && delays == 4 && !waits && !detaches);
  assert(strstr(messages, "attempt=5/5 errno="));

  reset();
  assert(!sm_remote_process_attach(0) && errno == EINVAL && !attaches);
  failures_left = 5;
  attach_error = ESRCH;
  assert(!sm_remote_process_attach(456) && errno == ESRCH);
  assert(attaches == 1 && !delays);

  reset();
  wait_error = EINTR;
  assert(sm_remote_process_attach(456));
  assert(attaches == 1 && waits == 2 && !delays && !detaches);

  reset();
  wait_error = ECHILD;
  detach_failure = true;
  assert(!sm_remote_process_attach(456) && errno == ECHILD);
  assert(attaches == 1 && detaches == 1 && !delays);
  assert(strstr(messages, "attach wait failed:") && strstr(messages, "attach cleanup failed:"));

  reset();
  stopped = false;
  assert(!sm_remote_process_attach(456) && errno == ECHILD);
  assert(attaches == 1 && detaches == 1 && !delays);
  puts("ShellCore attach: bounded retries, delay, errors and wait cleanup passed");
  return 0;
}
