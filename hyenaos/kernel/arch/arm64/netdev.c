/* netdev.c — the network card the stack (net.c) sends and receives through:
 * a virtio one (QEMU virt), else an Intel e1000/e1000e found on PCI Express. */
#include <stdint.h>

extern int virtio_net_init(void), virtio_net_tx(const void *, uint32_t), virtio_net_rx(void *, uint32_t);
extern int e1000_tx(const void *, uint32_t), e1000_rx(void *, uint32_t);
extern int g_e1000_ready;
static int g_kind;                                /* 1 virtio, 2 e1000 */

int netdev_init(void) {
    if (virtio_net_init() == 0) g_kind = 1;
    else if (g_e1000_ready) g_kind = 2;
    return g_kind ? 0 : -1;
}
int netdev_tx(const void *f, uint32_t len) { return g_kind == 2 ? e1000_tx(f, len) : g_kind == 1 ? virtio_net_tx(f, len) : -1; }
int netdev_rx(void *b, uint32_t max) { return g_kind == 2 ? e1000_rx(b, max) : g_kind == 1 ? virtio_net_rx(b, max) : 0; }
