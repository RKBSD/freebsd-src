/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026
 */

#include <sys/param.h>
#include <sys/bus.h>
#include <sys/eventhandler.h>
#include <sys/kernel.h>
#include <sys/malloc.h>
#include <sys/queue.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

#include <vm/vm.h>
#include <vm/vm_page.h>

#include <dev/iommu/iommu.h>
#include <dev/pci/pcireg.h>
#include <dev/pci/pcivar.h>

#include <arm64/iommu/smmuvar.h>

#include "iommu.h"

SYSCTL_DECL(_hw_vmm);
SYSCTL_NODE(_hw_vmm, OID_AUTO, iommu, CTLFLAG_RW | CTLFLAG_MPSAFE, 0,
    "bhyve iommu parameters");

static int iommu_enable = 1;
SYSCTL_INT(_hw_vmm_iommu, OID_AUTO, enable, CTLFLAG_RDTUN, &iommu_enable, 0,
    "Enable use of I/O MMU (required for PCI passthrough).");

static int iommu_debug;
SYSCTL_INT(_hw_vmm_iommu, OID_AUTO, debug, CTLFLAG_RWTUN, &iommu_debug, 0,
    "Enable verbose VMM IOMMU debug logging");

static int iommu_map_debug_limit = 16;
SYSCTL_INT(_hw_vmm_iommu, OID_AUTO, map_debug_limit, CTLFLAG_RWTUN,
    &iommu_map_debug_limit, 0, "Maximum IOMMU page mappings to log per boot");

static int iommu_map_debug_count;

static MALLOC_DEFINE(M_VMM_IOMMU, "vmm_iommu", "arm64 vmm iommu domains");

struct vmm_iommu_ctx {
	device_t dev;
	struct iommu_ctx *ioctx;
	SLIST_ENTRY(vmm_iommu_ctx) link;
};

struct vmm_iommu_domain {
	vm_paddr_t maxaddr;
	struct iommu_unit *unit;
	struct iommu_domain *iodom;
	SLIST_HEAD(, vmm_iommu_ctx) ctxs;
};

void
iommu_cleanup(void)
{
}

void *
iommu_host_domain(void)
{
	return (NULL);
}

void *
iommu_create_domain(vm_paddr_t maxaddr)
{
	struct vmm_iommu_domain *dom;

	if (!iommu_enable)
		return (NULL);

	dom = malloc(sizeof(*dom), M_VMM_IOMMU, M_WAITOK | M_ZERO);
	dom->maxaddr = maxaddr;
	SLIST_INIT(&dom->ctxs);
	if (iommu_debug)
		printf("vmm_iommu: create domain %p maxaddr %#jx\n", dom,
		    (uintmax_t)maxaddr);
	return (dom);
}

void
iommu_destroy_domain(void *arg)
{
	struct vmm_iommu_domain *dom;
	struct vmm_iommu_ctx *ctx;

	dom = arg;
	if (dom == NULL)
		return;
	if (iommu_debug)
		printf("vmm_iommu: destroy domain %p\n", dom);

	while ((ctx = SLIST_FIRST(&dom->ctxs)) != NULL) {
		SLIST_REMOVE_HEAD(&dom->ctxs, link);
		if (ctx->ioctx != NULL)
			smmu_vmm_ctx_free(ctx->ioctx);
		free(ctx, M_VMM_IOMMU);
	}

	if (dom->iodom != NULL)
		smmu_vmm_domain_free(dom->iodom);
	free(dom, M_VMM_IOMMU);
}

int
iommu_create_mapping(void *arg, vm_paddr_t gpa, vm_paddr_t hpa, size_t len)
{
	struct vmm_iommu_domain *dom;
	vm_page_t ma;
	int error;

	dom = arg;
	if (dom == NULL || dom->iodom == NULL)
		return (ENXIO);
	if ((gpa | hpa | len) & PAGE_MASK || len == 0)
		return (EINVAL);

	for (; len > 0; len -= PAGE_SIZE, gpa += PAGE_SIZE, hpa += PAGE_SIZE) {
		ma = PHYS_TO_VM_PAGE(hpa);
		if (iommu_debug &&
		    iommu_map_debug_count < iommu_map_debug_limit) {
			iommu_map_debug_count++;
			printf("vmm_iommu: map #%d gpa %#jx hpa %#jx\n",
			    iommu_map_debug_count, (uintmax_t)gpa,
			    (uintmax_t)hpa);
		}
		error = smmu_vmm_map(dom->iodom, gpa, &ma, PAGE_SIZE,
		    VM_PROT_READ | VM_PROT_WRITE);
		if (error != 0)
			return (error);
	}
	return (0);
}

int
iommu_remove_mapping(void *arg, vm_paddr_t gpa, size_t len)
{
	struct vmm_iommu_domain *dom;
	int error;

	dom = arg;
	if (dom == NULL || dom->iodom == NULL)
		return (ENXIO);
	if ((gpa | len) & PAGE_MASK || len == 0)
		return (EINVAL);

	for (; len > 0; len -= PAGE_SIZE, gpa += PAGE_SIZE) {
		error = smmu_vmm_unmap(dom->iodom, gpa, PAGE_SIZE);
		if (error != 0)
			return (error);
	}
	return (0);
}

int
iommu_add_device(void *arg, device_t dev, uint16_t rid __unused)
{
	struct vmm_iommu_domain *dom;
	struct vmm_iommu_ctx *ctx;
	struct iommu_unit *unit;
	int error;

	dom = arg;
	if (dom == NULL)
		return (0);

	unit = iommu_find(dev, true);
	if (unit == NULL) {
		if (iommu_debug)
			device_printf(dev, "vmm_iommu: no iommu unit\n");
		return (ENXIO);
	}
	if (dom->unit != NULL && dom->unit != unit)
		return (EXDEV);

	if (dom->iodom == NULL) {
		dom->iodom = smmu_vmm_domain_alloc(unit, dom->maxaddr);
		if (dom->iodom == NULL) {
			if (iommu_debug)
				device_printf(dev,
				    "vmm_iommu: smmu domain alloc failed\n");
			return (ENXIO);
		}
		dom->unit = unit;
		if (iommu_debug)
			device_printf(dev,
			    "vmm_iommu: allocated smmu domain %p\n",
			    dom->iodom);
	}

	ctx = malloc(sizeof(*ctx), M_VMM_IOMMU, M_WAITOK | M_ZERO);
	ctx->dev = dev;
	error = smmu_vmm_ctx_alloc(dom->iodom, dev, &ctx->ioctx);
	if (error != 0) {
		if (iommu_debug)
			device_printf(dev, "vmm_iommu: ctx alloc failed: %d\n",
			    error);
		free(ctx, M_VMM_IOMMU);
		return (error);
	}
	SLIST_INSERT_HEAD(&dom->ctxs, ctx, link);
	if (iommu_debug)
		device_printf(dev, "vmm_iommu: added ctx %p rid %#x\n",
		    ctx->ioctx, pci_get_rid(dev));
	return (0);
}

int
iommu_remove_device(void *arg, device_t dev, uint16_t rid __unused)
{
	struct vmm_iommu_domain *dom;
	struct vmm_iommu_ctx *ctx, *tmp;

	dom = arg;
	if (dom == NULL)
		return (0);

	SLIST_FOREACH_SAFE(ctx, &dom->ctxs, link, tmp) {
		if (ctx->dev != dev)
			continue;
		SLIST_REMOVE(&dom->ctxs, ctx, vmm_iommu_ctx, link);
		if (iommu_debug)
			device_printf(dev,
			    "vmm_iommu: removing ctx %p rid %#x\n",
			    ctx->ioctx, pci_get_rid(dev));
		if (ctx->ioctx != NULL)
			smmu_vmm_ctx_free(ctx->ioctx);
		free(ctx, M_VMM_IOMMU);
		return (0);
	}
	return (ENOENT);
}

int
iommu_invalidate_tlb(void *arg)
{
	struct vmm_iommu_domain *dom;

	dom = arg;
	if (dom == NULL || dom->iodom == NULL)
		return (0);
	if (iommu_debug)
		printf("vmm_iommu: invalidate domain %p iodom %p\n", dom,
		    dom->iodom);
	return (smmu_vmm_invalidate_tlb(dom->iodom));
}
