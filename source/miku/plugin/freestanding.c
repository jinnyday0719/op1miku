
#include <stddef.h>

void *memset(void *destination, int value, size_t bytes)
{
    unsigned char *out = destination;
    while (bytes--) {
        *out++ = (unsigned char)value;
    }
    return destination;
}

void *memcpy(void *destination, const void *source, size_t bytes)
{
    unsigned char *out = destination;
    const unsigned char *in = source;
    while (bytes--) {
        *out++ = *in++;
    }
    return destination;
}

int memcmp(const void *left, const void *right, size_t bytes)
{
    const unsigned char *a = left, *b = right;
    while (bytes--) {
        int difference = (int)*a++ - (int)*b++;
        if (difference) {
            return difference;
        }
    }
    return 0;
}

int strcmp(const char *left, const char *right)
{
    const unsigned char *a = (const unsigned char *)left;
    const unsigned char *b = (const unsigned char *)right;
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return (int)*a - (int)*b;
}
