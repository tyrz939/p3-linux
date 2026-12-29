// SPDX-License-Identifier: GPL-2.0
/*
 * p3_nv11_probe.c - Minimal out-of-tree PCI diagnostic module for p3-linux.
 *
 * Proves out the cross-compile -> SSH deploy -> insmod -> dmesg -> rmmod
 * development workflow ahead of GeForce2 MX (NV11) driver development.
 * Scans PCI bus for NVIDIA GPUs (0x10de) and Intel 815 host/AGP bridges (0x8086).
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/pci.h>

#define PCI_VENDOR_NVIDIA 0x10de
#define PCI_VENDOR_INTEL  0x8086

static int __init p3_nv11_probe_init(void)
{
	struct pci_dev *pdev = NULL;
	int found_nv = 0;

	pr_info("p3_nv11_probe: scanning PCI bus on ASUS TUSL2-C / P3 target\n");

	for_each_pci_dev(pdev) {
		if (pdev->vendor == PCI_VENDOR_NVIDIA) {
			found_nv++;
			pr_info("p3_nv11_probe: NVIDIA device %s [%04x:%04x] rev 0x%02x irq=%u\n",
				pci_name(pdev), pdev->vendor, pdev->device,
				pdev->revision, pdev->irq);
			pr_info("p3_nv11_probe:   BAR0 (MMIO): %pR\n", &pdev->resource[0]);
			pr_info("p3_nv11_probe:   BAR1 (VRAM): %pR\n", &pdev->resource[1]);
		} else if (pdev->vendor == PCI_VENDOR_INTEL &&
			   (pdev->device == 0x1130 || pdev->device == 0x1131)) {
			pr_info("p3_nv11_probe: Intel 815 chipset device %s [%04x:%04x]\n",
				pci_name(pdev), pdev->vendor, pdev->device);
		}
	}

	if (!found_nv)
		pr_info("p3_nv11_probe: no NVIDIA PCI/AGP GPU detected (expected in QEMU)\n");

	return 0;
}

static void __exit p3_nv11_probe_exit(void)
{
	pr_info("p3_nv11_probe: unloaded cleanly\n");
}

module_init(p3_nv11_probe_init);
module_exit(p3_nv11_probe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("p3-linux");
MODULE_DESCRIPTION("Minimal PCI probe template for GeForce2 MX (NV11) driver bring-up");
