// Minimal POSIX emulation shims for the Nintendo Switch (devkitA64/newlib)
// build.  Included by platform/core sources that need mmap() on desktop Linux.
#pragma once
#ifdef __SWITCH__
#include <cstdlib>
#include <cstring>
#include <unistd.h>

#ifndef PROT_READ
#define PROT_READ 1
#endif
#ifndef MAP_PRIVATE
#define MAP_PRIVATE 2
#endif
#ifndef MAP_FAILED
#define MAP_FAILED ((void *)-1)
#endif

// newlib has no mmap().  Read the whole file into heap memory instead.  ARC
// archives are opened read-only for the lifetime of the process anyway.
static inline void *mmap(void *, size_t len, int, int, int fd, off_t) {
    if (len == 0) return MAP_FAILED;
    void *p = std::malloc(len);
    if (!p) return MAP_FAILED;
    size_t done = 0;
    while (done < len) {
        ssize_t r = ::read(fd, (char *)p + done, len - done);
        if (r <= 0) break;
        done += (size_t)r;
    }
    if (done != len) {
        std::free(p);
        return MAP_FAILED;
    }
    return p;
}
static inline int munmap(void *p, size_t) {
    std::free(p);
    return 0;
}
#endif
