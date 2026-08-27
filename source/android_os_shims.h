/* MIT license; see LICENSE. */

#ifndef PVZ2_ANDROID_OS_SHIMS_H
#define PVZ2_ANDROID_OS_SHIMS_H

#include <stddef.h>
#include <sys/types.h>

#ifndef IOVEC_DEFINED
#define IOVEC_DEFINED
struct iovec { void *iov_base; size_t iov_len; };
#endif

void *mmap_fake(void *addr, size_t length, int prot, int flags, int fd, off_t offset);
int   munmap_fake(void *addr, size_t length);
int   mlock_fake(const void *addr, size_t len);
int   munlock_fake(const void *addr, size_t len);

void *dlopen_fake(const char *filename, int flag);
void *dlsym_fake(void *handle, const char *symbol);
int   dlclose_fake(void *handle);
int   dladdr_fake(const void *addr, void *info);

int  socket_fake(int domain, int type, int protocol);
int  connect_fake(int fd, const void *addr, unsigned len);
int  setsockopt_fake(int fd, int level, int optname, const void *optval, unsigned optlen);
int  shutdown_fake(int fd, int how);
int  poll_fake(void *fds, unsigned long nfds, int timeout);
ssize_t writev_fake(int fd, const struct iovec *iov, int iovcnt);

void *getenv_fake(const char *name);
int   system_fake(const char *command);
int   fcntl_fake(int fd, int cmd, ...);
int   getpriority_fake(int which, int who);
int   setpriority_fake(int which, int who, int prio);
char *getcwd_fake(char *buf, size_t size);
int   chdir_fake(const char *path);
int   mkdir_fake(const char *path, unsigned int mode);
int   readlink_fake(const char *path, char *buf, size_t bufsiz);
int   utime_fake(const char *path, const void *times);
char *strcasestr_fake(const char *haystack, const char *needle);

char *setlocale_fake(int category, const char *locale);
int   statfs_fake(const char *path, void *buf);
int   fnmatch_fake(const char *pattern, const char *string, int flags);
void *getpwuid_fake(unsigned uid);
int   pthread_getschedparam_fake(void *thread, int *policy, void *param);
int   pthread_setschedparam_fake(void *thread, int policy, const void *param);

int   geteuid_fake(void);
int   pthread_setname_np_fake(void *thread, const char *name);
int   sigaction_fake(int signum, const void *act, void *oldact);

#endif
