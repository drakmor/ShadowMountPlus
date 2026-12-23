#include "sm_platform.h"
#include "sm_exec_permissions.h"

int sm_add_exec_permission(const char *path) {
  struct stat st;
  if (lstat(path, &st) != 0)
    return errno == ENOENT ? 0 : -1;
  if (!S_ISREG(st.st_mode))
    return 0;

  mode_t mode = st.st_mode & 07777;
  if ((mode & SM_EXEC_PERMISSION_BITS) == SM_EXEC_PERMISSION_BITS)
    return 0;
  // Keep the checked inode open so replacing the path cannot redirect chmod.
  // Nonblocking open also avoids waiting if a regular file becomes a FIFO.
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0)
    return -1;

  int result = -1;
  struct stat opened;
  if (fstat(fd, &opened) != 0)
    goto done;
  if (!S_ISREG(opened.st_mode) || opened.st_dev != st.st_dev ||
      opened.st_ino != st.st_ino) {
    errno = EAGAIN;
    goto done;
  }
  mode = opened.st_mode & 07777;
  if ((mode & SM_EXEC_PERMISSION_BITS) == SM_EXEC_PERMISSION_BITS)
    result = 0;
  else if (fchmod(fd, mode | SM_EXEC_PERMISSION_BITS) == 0)
    result = 1;

done:
  {
    int saved_errno = errno;
    int close_result = close(fd);
    if (result < 0)
      errno = saved_errno;
    else if (close_result != 0)
      result = -1;
  }
  return result;
}
