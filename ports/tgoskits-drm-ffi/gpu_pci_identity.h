/* SPDX-License-Identifier: MIT
 * Read-only, owner-derived PCI identity for the Linux sysfs DRM projection.
 * NaSeed's existing bus enumerator remains the sole source of hardware data.
 */
#ifndef NAS_TGOS_GPU_PCI_IDENTITY_H
#define NAS_TGOS_GPU_PCI_IDENTITY_H
#include <stdint.h>
struct nas_tgos_gpu_pci_identity {
    uint32_t domain,bus,slot,function;
    uint32_t vendor,device,subvendor,subdevice,revision;
};
int nas_tgos_original_gpu_pci_identity(struct nas_tgos_gpu_pci_identity *out);
/* The native GPU is a REAL platform VirtIO-MMIO device, not a PCI function.
 * Project its actual FDT-discovered physical aperture into sysfs. */
struct nas_tgos_gpu_mmio_identity {
    uint64_t physical_base;
    uint32_t mapped_bytes;
    uint32_t vendor_id;
    uint32_t device_id;
};
int nas_tgos_original_gpu_mmio_identity(struct nas_tgos_gpu_mmio_identity *out);
#endif
