/* Host stub: not SHA-256, only a function where different input gives
 * different output. The login logic is under test here, not the hash. */
#ifndef STUB_MBEDTLS_MD_H
#define STUB_MBEDTLS_MD_H
#include <stddef.h>
#include <stdint.h>
typedef int mbedtls_md_info_t;
#define MBEDTLS_MD_SHA256 1
static inline const mbedtls_md_info_t *mbedtls_md_info_from_type(int type)
{
    static const mbedtls_md_info_t info = 1;
    (void)type;
    return &info;
}
static inline int mbedtls_md(const mbedtls_md_info_t *info, const unsigned char *in,
                             size_t len, unsigned char *out)
{
    (void)info;
    uint64_t h = 14695981039346656037ull;
    for (size_t i = 0; i < len; i++) {
        h = (h ^ in[i]) * 1099511628211ull;
    }
    for (int i = 0; i < 32; i++) {
        h = (h ^ (unsigned)i) * 1099511628211ull;
        out[i] = (unsigned char)(h >> 32);
    }
    return 0;
}
#endif
