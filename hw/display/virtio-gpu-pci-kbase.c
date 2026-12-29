/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * VirtIO-GPU PCI device for Mali kbase Native Context (virtio-kbase)
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "hw/pci/pci.h"
#include "hw/core/qdev-properties.h"
#include "hw/virtio/virtio.h"
#include "hw/virtio/virtio-bus.h"
#include "hw/virtio/virtio-gpu-pci.h"
#include "qom/object.h"

#define TYPE_VIRTIO_GPU_KBASE_PCI "virtio-gpu-kbase-pci"
OBJECT_DECLARE_SIMPLE_TYPE(VirtIOGPUKbasePCI, VIRTIO_GPU_KBASE_PCI)

struct VirtIOGPUKbasePCI {
    VirtIOGPUPCIBase parent_obj;

    VirtIOGPUKbase vdev;
};

static void virtio_gpu_kbase_pci_initfn(Object *obj)
{
    VirtIOGPUKbasePCI *dev = VIRTIO_GPU_KBASE_PCI(obj);

    virtio_instance_init_common(obj, &dev->vdev, sizeof(dev->vdev),
                                TYPE_VIRTIO_GPU_KBASE);
    VIRTIO_GPU_PCI_BASE(obj)->vgpu = VIRTIO_GPU_BASE(&dev->vdev);
}

static void virtio_gpu_kbase_pci_class_init(ObjectClass *klass, const void *data)
{
    PCIDeviceClass *pc = PCI_DEVICE_CLASS(klass);

    /* Allow a Windows INF to distinguish kbase from generic virtio-gpu. */
    pc->subsystem_vendor_id = PCI_VENDOR_ID_REDHAT_QUMRANET;
    pc->subsystem_id = 0x5061;
}

static const VirtioPCIDeviceTypeInfo virtio_gpu_kbase_pci_info = {
    .generic_name = TYPE_VIRTIO_GPU_KBASE_PCI,
    .parent = TYPE_VIRTIO_GPU_PCI_BASE,
    .instance_size = sizeof(VirtIOGPUKbasePCI),
    .class_init = virtio_gpu_kbase_pci_class_init,
    .instance_init = virtio_gpu_kbase_pci_initfn,
};
module_obj(TYPE_VIRTIO_GPU_KBASE_PCI);
module_kconfig(VIRTIO_PCI);

static void virtio_gpu_kbase_pci_register_types(void)
{
    virtio_pci_types_register_insecure(&virtio_gpu_kbase_pci_info);
}

type_init(virtio_gpu_kbase_pci_register_types)

module_dep("hw-display-virtio-gpu-pci");
