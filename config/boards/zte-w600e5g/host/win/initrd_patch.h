#ifndef WIN_INITRD_PATCH_H
#define WIN_INITRD_PATCH_H
#include <stdint.h>
#include <stddef.h>

typedef struct {
    const uint8_t *agent_script; size_t agent_script_len;
    const uint8_t *agent_unit; size_t agent_unit_len;
    const uint8_t *mkbootimg_py; size_t mkbootimg_py_len;
    const uint8_t *hook_script; size_t hook_script_len;
} InjectFiles;

int patch_initrd(const uint8_t *in, size_t inlen, const InjectFiles *inj,
                 const uint8_t *logo, size_t logolen,
                 uint8_t **out, size_t *outlen, char *err, size_t errsz);
#endif
