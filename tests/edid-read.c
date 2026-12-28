/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <unistd.h>

ssize_t __wrap_read(int fd, void *data, size_t size);

/* glibc can lower a variable-length read to __read_chk. Keep its bounds
 * check and route reads on the synthetic bridge descriptors to the mock. */
ssize_t __wrap___read_chk(int fd, void *data, size_t size, size_t capacity)
{
    assert(size <= capacity);
    return __wrap_read(fd, data, size);
}
