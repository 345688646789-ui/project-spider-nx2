// SPDX-License-Identifier: GPL-2.0-or-later
// The game opens /data/cache.bin while loading its title assets. This is a
// regular file under the runner's private data area; /app0 stays read-only.
static int open_title_cache(const char *path, int flags, int mode)
{
    if ((flags & ~(3 | 8 | 0x200 | 0x400 | 0x800)) || (flags & 3) == 3) {
        errno = EINVAL;
        return -1;
    }
    int access = (flags & 3) == 2 ? O_RDWR : (flags & 3) == 1 ? O_WRONLY : O_RDONLY;
    if (flags & 8) access |= O_APPEND;
    if (flags & 0x200) access |= O_CREAT;
    if (flags & 0x400) access |= O_TRUNC;
    if (flags & 0x800) access |= O_EXCL;
    int perms = mode & 0777;
#ifdef __SWITCH__
    // The SD device is FAT. All directory components here are runner-owned.
    char data[sizeof(active->user_root) + 6];
    snprintf(data, sizeof(data), "%s/data", active->user_root);
    if (access & O_CREAT) {
        for (char *s = data; *s; ++s) {
            if (*s != '/' || s == data || s[-1] == ':') continue;
            *s = 0;
            int rc = mkdir(data, 0700);
            *s = '/';
            if (rc && errno != EEXIST) return -1;
        }
        if (mkdir(data, 0700) && errno != EEXIST) return -1;
    }
    return open(path, access, perms);
#else
    (void)path;
    int root = open(active->user_root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (root < 0) return -1;
    int data = -1, fd = -1;
    if (!(access & O_CREAT) || !mkdirat(root, "data", 0700) || errno == EEXIST)
        data = openat(root, "data", O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (data >= 0)
        fd = openat(data, "cache.bin", access | O_NOFOLLOW, perms);
    int saved = errno;
    if (data >= 0) close(data);
    close(root);
    errno = saved;
    return fd;
#endif
}
