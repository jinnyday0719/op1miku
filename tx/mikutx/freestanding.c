#include <stddef.h>

void *memcpy(void *destination, const void *source, size_t bytes)
{
    unsigned char *out = destination;
    const unsigned char *in = source;
    while (bytes--)
        *out++ = *in++;
    return destination;
}

int memcmp(const void *left, const void *right, size_t bytes)
{
    const unsigned char *a = left, *b = right;
    while (bytes--) {
        int difference = (int)*a++ - (int)*b++;
        if (difference)
            return difference;
    }
    return 0;
}
