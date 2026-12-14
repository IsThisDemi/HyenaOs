/* xau_stub.c — the libXau/libXdmcp entry points libxcb references.
 *
 * hyena-wl's only X connection is the window manager's private socket
 * handed over by Xwayland (-wm), which needs no authorization; Alpine ships
 * no static libXau, so these stand in: no cookie is ever found. */
#include <stddef.h>

typedef struct xauth Xauth;
Xauth *XauGetBestAuthByAddr(unsigned short family, unsigned short addr_len, const char *addr,
                            unsigned short num_len, const char *num, int types_len, char **types, const int *type_lens) {
    (void)family; (void)addr_len; (void)addr; (void)num_len; (void)num; (void)types_len; (void)types; (void)type_lens;
    return NULL;
}
void XauDisposeAuth(Xauth *auth) { (void)auth; }
void XdmcpWrap(unsigned char *input, unsigned char *wrapper, unsigned char *output, int bytes) {
    (void)input; (void)wrapper; (void)output; (void)bytes;
}
