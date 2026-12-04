/* msyscompare.py: on 7.3, what mercury6-bdma's channels and descriptors hold where the dmaengine and virt-dma helpers
 * it imports touch them; on 4.9 (no provider), the DMA API's operations. */
#include "klayout.h"
#include <linux/dmaengine.h>
#include <linux/dma-mapping.h>
#include <linux/version.h>

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 10, 0)
KL(OPS_ALLOC, offsetof(struct dma_map_ops, alloc));
KL(OPS_FREE, offsetof(struct dma_map_ops, free));
KL(OPS_SIZE, sizeof(struct dma_map_ops));
#else
#include "virt-dma.h"

KL(CHAN_DEVICE, offsetof(struct dma_chan, device));
KL(TX_CHAN, offsetof(struct dma_async_tx_descriptor, chan));
KL(TX_COOKIE, offsetof(struct dma_async_tx_descriptor, cookie));
KL(VC_CHAN, offsetof(struct virt_dma_chan, chan));
KL(VC_ALLOCATED, offsetof(struct virt_dma_chan, desc_allocated));
KL(VC_SUBMITTED, offsetof(struct virt_dma_chan, desc_submitted));
KL(VC_ISSUED, offsetof(struct virt_dma_chan, desc_issued));
KL(VC_COMPLETED, offsetof(struct virt_dma_chan, desc_completed));
KL(VC_TERMINATED, offsetof(struct virt_dma_chan, desc_terminated));
KL(VD_TX, offsetof(struct virt_dma_desc, tx));
KL(VD_NODE, offsetof(struct virt_dma_desc, node));
#endif
