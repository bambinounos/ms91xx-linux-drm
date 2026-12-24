/* Copyright (C) 2023 MacroSilicon Technology Co., Ltd.
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * msdisp_drm_gem.c -- Drm driver for MacroSilicon chip 913x and 912x
 */


#include <linux/sched.h>
#include <linux/version.h>
#if KERNEL_VERSION(5, 18, 0) <= LINUX_VERSION_CODE
#include <linux/mm.h>
#endif
#if KERNEL_VERSION(5, 18, 0) <= LINUX_VERSION_CODE
#elif KERNEL_VERSION(5, 11, 0) <= LINUX_VERSION_CODE
#include <linux/dma-buf-map.h>
#endif
#if KERNEL_VERSION(5, 16, 0) <= LINUX_VERSION_CODE
#include <drm/drm_prime.h>
#include <drm/drm_file.h>
#include <drm/drm_print.h>
#elif KERNEL_VERSION(5, 5, 0) <= LINUX_VERSION_CODE || defined(EL8)
#else
#include <drm/drmP.h>
#endif
#include "msdisp_drm_drv.h"
#include <linux/shmem_fs.h>
#include <linux/vmalloc.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/scatterlist.h>
#include <drm/drm_cache.h>

#if KERNEL_VERSION(6, 13, 0) <= LINUX_VERSION_CODE
MODULE_IMPORT_NS("DMA_BUF");
#elif KERNEL_VERSION(5, 16, 0) <= LINUX_VERSION_CODE
MODULE_IMPORT_NS(DMA_BUF);
#endif

#if KERNEL_VERSION(5, 11, 0) <= LINUX_VERSION_CODE || defined(EL8)
static int msdisp_drm_prime_pin(struct drm_gem_object *obj);
static void msdisp_drm_prime_unpin(struct drm_gem_object *obj);

static const struct vm_operations_struct msdisp_drm_gem_vm_ops = {
	.fault = msdisp_drm_gem_fault,
	.open = drm_gem_vm_open,
	.close = drm_gem_vm_close,
};

#if KERNEL_VERSION(5, 18, 0) <= LINUX_VERSION_CODE
/* No driver .vmap/.vunmap was ever wired up, which drm_client_buffer_vmap()
 * (used by fbdev emulation, see msdisp_drm_fbdev_probe() in msdisp_drm_fb.c)
 * needs. Wrap the existing msdisp_drm_gem_vmap()/vunmap() -- already used
 * for real scanout in msdisp_drm_modeset.c -- in the standard
 * struct iosys_map signature. */
static int msdisp_drm_gem_object_vmap(struct drm_gem_object *obj, struct iosys_map *map)
{
	struct msdisp_drm_gem_object *bo = to_msdisp_drm_bo(obj);
	int ret;

	ret = msdisp_drm_gem_vmap(bo);
	if (ret)
		return ret;

	if (bo->vmap_is_iomem)
		iosys_map_set_vaddr_iomem(map, bo->vmapping);
	else
		iosys_map_set_vaddr(map, bo->vmapping);

	return 0;
}

static void msdisp_drm_gem_object_vunmap(struct drm_gem_object *obj, struct iosys_map *map)
{
	msdisp_drm_gem_vunmap(to_msdisp_drm_bo(obj));
}
#endif

static struct drm_gem_object_funcs gem_obj_funcs = {
	.free = msdisp_drm_gem_free_object,
	.pin = msdisp_drm_prime_pin,
	.unpin = msdisp_drm_prime_unpin,
#if KERNEL_VERSION(5, 18, 0) <= LINUX_VERSION_CODE
	.vmap = msdisp_drm_gem_object_vmap,
	.vunmap = msdisp_drm_gem_object_vunmap,
#endif
	.vm_ops = &msdisp_drm_gem_vm_ops,
	.export = drm_gem_prime_export,
	.get_sg_table = msdisp_drm_prime_get_sg_table,
};
#endif

static bool msdisp_drm_was_called_by_mutter(void)
{
	char task_comm[TASK_COMM_LEN] = { 0 };

	get_task_comm(task_comm, current);

	return strcmp(task_comm, "gnome-shell") == 0;
}

static bool msdisp_sg_table_has_valid_pages(const struct sg_table *sgt,
					    size_t min_bytes)
{
	struct scatterlist *s;
	size_t total = 0;
	unsigned int i;

	if (!sgt || !sgt->sgl || sgt->orig_nents == 0)
		return false;

	for_each_sg(sgt->sgl, s, sgt->orig_nents, i) {
		if (!s || !sg_page(s))
			return false;
		total += s->length;
	}

	return total >= min_bytes;
}

uint32_t msdisp_drm_gem_object_handle_lookup(struct drm_file *filp,
				       struct drm_gem_object *obj)
{
	uint32_t it_handle = 0;
	struct drm_gem_object *it_obj = NULL;

	spin_lock(&filp->table_lock);
	idr_for_each_entry(&filp->object_idr, it_obj, it_handle) {
		if (it_obj == obj)
			break;
	}
	spin_unlock(&filp->table_lock);

	if (!it_obj)
		it_handle = 0;

	return it_handle;
}

static struct msdisp_drm_gem_object *
msdisp_drm_gem_alloc_object_internal(struct drm_device *dev, size_t size,
				     bool is_private)
{
	struct msdisp_drm_gem_object *obj;

	size = PAGE_ALIGN(size);
	if (!size)
		return NULL;

	obj = kzalloc(sizeof(*obj), GFP_KERNEL);
	if (obj == NULL)
		return NULL;

	if (is_private) {
		drm_gem_private_object_init(dev, &obj->base, size);
	} else if (drm_gem_object_init(dev, &obj->base, size) != 0) {
		kfree(obj);
		return NULL;
	}

#if KERNEL_VERSION(5, 4, 0) <= LINUX_VERSION_CODE || defined(EL8)
	dma_resv_init(&obj->_resv);
#else
	reservation_object_init(&obj->_resv);
#endif
	obj->resv = &obj->_resv;

#if KERNEL_VERSION(5, 11, 0) <= LINUX_VERSION_CODE || defined(EL8)
	obj->base.funcs = &gem_obj_funcs;
#endif

	obj->allow_sw_cursor_rect_updates = false;

	mutex_init(&obj->pages_lock);

	return obj;
}

struct msdisp_drm_gem_object *msdisp_drm_gem_alloc_object(struct drm_device *dev,
					      size_t size)
{
	return msdisp_drm_gem_alloc_object_internal(dev, size, false);
}

static int msdisp_drm_gem_create(struct drm_file *file,
		struct drm_device *dev, uint64_t size, uint32_t *handle_p)
{
	struct msdisp_drm_gem_object *obj;
	int ret;
	u32 handle;

	size = roundup(size, PAGE_SIZE);

	obj = msdisp_drm_gem_alloc_object(dev, size);
	if (obj == NULL)
		return -ENOMEM;

	ret = drm_gem_handle_create(file, &obj->base, &handle);
	if (ret) {
		drm_gem_object_release(&obj->base);
		kfree(obj);
		return ret;
	}
#if KERNEL_VERSION(5, 9, 0) <= LINUX_VERSION_CODE || defined(EL8)
	drm_gem_object_put(&obj->base);
#else
	drm_gem_object_put_unlocked(&obj->base);
#endif
	obj->allow_sw_cursor_rect_updates = msdisp_drm_was_called_by_mutter();
	*handle_p = handle;
	return 0;
}

static int msdisp_drm_align_pitch(int width, int cpp)
{
	int aligned = width;
	int pitch_mask = 0;

	switch (cpp) {
	case 1:
		pitch_mask = 255;
		break;
	case 2:
		pitch_mask = 127;
		break;
	case 3:
	case 4:
		pitch_mask = 63;
		break;
	}

	aligned += pitch_mask;
	aligned &= ~pitch_mask;
	return aligned * cpp;
}

int msdisp_drm_dumb_create(struct drm_file *file, struct drm_device *dev, struct drm_mode_create_dumb *args)
{
	args->pitch = msdisp_drm_align_pitch(args->width, DIV_ROUND_UP(args->bpp, 8));

	args->size = args->pitch * args->height;
	return msdisp_drm_gem_create(file, dev, args->size, &args->handle);
}

int msdisp_drm_gem_mmap(struct file *filp, struct vm_area_struct *vma)
{
	int ret;

	ret = drm_gem_mmap(filp, vma);
	if (ret)
		return ret;
	
#if KERNEL_VERSION(6, 6, 0) <= LINUX_VERSION_CODE
	vm_flags_clear(vma, VM_PFNMAP);
	vm_flags_set(vma, VM_MIXEDMAP);
#else
	vma->vm_flags &= ~VM_PFNMAP;
	vma->vm_flags |= VM_MIXEDMAP;
#endif

	return ret;
}

#if KERNEL_VERSION(4, 17, 0) <= LINUX_VERSION_CODE
vm_fault_t msdisp_drm_gem_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
#else
int msdisp_drm_gem_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
#endif
	struct msdisp_drm_gem_object *obj = to_msdisp_drm_bo(vma->vm_private_data);
	struct page *page;
	unsigned int page_offset;
	int ret = 0;

	page_offset = (vmf->address - vma->vm_start) >> PAGE_SHIFT;

	if (!obj->pages || page_offset >= (obj->base.size >> PAGE_SHIFT))
		return VM_FAULT_SIGBUS;

	page = obj->pages[page_offset];
	if (!page)
		return VM_FAULT_SIGBUS;
	ret = vm_insert_page(vma, vmf->address, page);
	switch (ret) {
	case -EAGAIN:
	case 0:
	case -ERESTARTSYS:
		return VM_FAULT_NOPAGE;
	case -ENOMEM:
		return VM_FAULT_OOM;
	default:
		return VM_FAULT_SIGBUS;
	}
	return VM_FAULT_SIGBUS;
}

static int msdisp_drm_gem_get_pages(struct msdisp_drm_gem_object *obj,
			      __always_unused gfp_t gfpmask)
{
	struct page **pages;

	if (obj->pages)
		return 0;

	pages = drm_gem_get_pages(&obj->base);

	if (IS_ERR(pages))
		return PTR_ERR(pages);

	obj->pages = pages;

#if defined(CONFIG_X86)
	drm_clflush_pages(obj->pages, DIV_ROUND_UP(obj->base.size, PAGE_SIZE));
#endif

	return 0;
}

static void msdisp_drm_gem_put_pages(struct msdisp_drm_gem_object *obj)
{
	if (obj->base.import_attach) {
		kvfree(obj->pages);
		obj->pages = NULL;
		return;
	}

	drm_gem_put_pages(&obj->base, obj->pages, false, false);
	obj->pages = NULL;
}

static int msdisp_drm_pin_pages(struct msdisp_drm_gem_object *obj)
{
	int ret = 0;

	mutex_lock(&obj->pages_lock);
	if (obj->pages_pin_count++ == 0) {
		ret = msdisp_drm_gem_get_pages(obj, GFP_KERNEL);
		if (ret)
			obj->pages_pin_count--;
	}
	mutex_unlock(&obj->pages_lock);
	return ret;
}

static void msdisp_drm_unpin_pages(struct msdisp_drm_gem_object *obj)
{
	mutex_lock(&obj->pages_lock);
	if (--obj->pages_pin_count == 0)
		msdisp_drm_gem_put_pages(obj);
	mutex_unlock(&obj->pages_lock);
}

static int msdisp_drm_gem_try_dma_buf_vmap(struct msdisp_drm_gem_object *obj)
{
	struct dma_buf *dmabuf;
	int ret;

	if (!obj || !obj->base.import_attach || !obj->base.import_attach->dmabuf)
		return -EINVAL;

	dmabuf = obj->base.import_attach->dmabuf;
#if KERNEL_VERSION(5, 18, 0) <= LINUX_VERSION_CODE
	{
		struct iosys_map map = IOSYS_MAP_INIT_VADDR(NULL);
#if KERNEL_VERSION(6, 2, 0) <= LINUX_VERSION_CODE
		ret = dma_buf_vmap_unlocked(dmabuf, &map);
#else
		ret = dma_buf_vmap(dmabuf, &map);
#endif
		if (ret || iosys_map_is_null(&map))
			return ret ? ret : -ENOMEM;
		obj->vmapping = map.is_iomem ? (void __force *)map.vaddr_iomem : map.vaddr;
		obj->vmap_is_iomem = map.is_iomem;
		obj->used_dma_buf_vmap = true;
		return 0;
	}
#elif KERNEL_VERSION(5, 11, 0) <= LINUX_VERSION_CODE || defined(EL8)
	{
		struct dma_buf_map map = DMA_BUF_MAP_INIT_VADDR(NULL);

		ret = dma_buf_vmap(dmabuf, &map);
		if (ret || dma_buf_map_is_null(&map))
			return ret ? ret : -ENOMEM;
		obj->vmapping = map.is_iomem ? (void __force *)map.vaddr_iomem : map.vaddr;
		obj->vmap_is_iomem = map.is_iomem;
		obj->used_dma_buf_vmap = true;
		return 0;
	}
#else
	obj->vmapping = dma_buf_vmap(dmabuf);
	if (!obj->vmapping)
		return -ENOMEM;
	obj->vmap_is_iomem = false;
	obj->used_dma_buf_vmap = true;
	return 0;
#endif
}

static int msdisp_drm_gem_import_populate_pages(struct msdisp_drm_gem_object *obj)
{
	struct dma_buf_attachment *attach = obj->base.import_attach;
	struct sg_table *sgt = obj->sg;
	bool mapped_here = false;
	int npages, i, ret;

	if (!attach || !attach->dmabuf)
		return -EINVAL;

	if (obj->pages)
		return 0;

	if (!sgt) {
#if KERNEL_VERSION(6, 2, 0) <= LINUX_VERSION_CODE
		sgt = dma_buf_map_attachment_unlocked(attach, DMA_BIDIRECTIONAL);
#else
		sgt = dma_buf_map_attachment(attach, DMA_BIDIRECTIONAL);
#endif
		if (IS_ERR(sgt))
			return PTR_ERR(sgt);
		mapped_here = true;
	}

	/* Exporters such as nv_dmabuf in CDMM (CoherentGPUMemoryMode="driver")
	 * or PFN-only vidmem mode intentionally leave sg_page(s) == NULL.
	 * Reject those cleanly so we never dereference NULL struct page* and
	 * Wayland compositors fall back to dumb buffers. */
	if (!msdisp_sg_table_has_valid_pages(sgt, attach->dmabuf->size)) {
		if (mapped_here) {
#if KERNEL_VERSION(6, 2, 0) <= LINUX_VERSION_CODE
			dma_buf_unmap_attachment_unlocked(attach, sgt, DMA_BIDIRECTIONAL);
#else
			dma_buf_unmap_attachment(attach, sgt, DMA_BIDIRECTIONAL);
#endif
		}
		return -EOPNOTSUPP;
	}

	npages = DIV_ROUND_UP(attach->dmabuf->size, PAGE_SIZE);
	obj->pages = kvmalloc_array(npages, sizeof(struct page *), GFP_KERNEL);
	if (!obj->pages) {
		if (mapped_here) {
#if KERNEL_VERSION(6, 2, 0) <= LINUX_VERSION_CODE
			dma_buf_unmap_attachment_unlocked(attach, sgt, DMA_BIDIRECTIONAL);
#else
			dma_buf_unmap_attachment(attach, sgt, DMA_BIDIRECTIONAL);
#endif
		}
		return -ENOMEM;
	}

#if KERNEL_VERSION(5, 12, 0) <= LINUX_VERSION_CODE || defined(EL8)
	ret = drm_prime_sg_to_page_array(sgt, obj->pages, npages);
#else
	ret = drm_prime_sg_to_page_addr_arrays(sgt, obj->pages, NULL, npages);
#endif
	if (ret) {
		kvfree(obj->pages);
		obj->pages = NULL;
		if (mapped_here) {
#if KERNEL_VERSION(6, 2, 0) <= LINUX_VERSION_CODE
			dma_buf_unmap_attachment_unlocked(attach, sgt, DMA_BIDIRECTIONAL);
#else
			dma_buf_unmap_attachment(attach, sgt, DMA_BIDIRECTIONAL);
#endif
		}
		return ret;
	}

	for (i = 0; i < npages; i++) {
		if (!obj->pages[i]) {
			kvfree(obj->pages);
			obj->pages = NULL;
			if (mapped_here) {
#if KERNEL_VERSION(6, 2, 0) <= LINUX_VERSION_CODE
				dma_buf_unmap_attachment_unlocked(attach, sgt, DMA_BIDIRECTIONAL);
#else
				dma_buf_unmap_attachment(attach, sgt, DMA_BIDIRECTIONAL);
#endif
			}
			return -EOPNOTSUPP;
		}
	}

	obj->sg = sgt;
	return 0;
}

int msdisp_drm_gem_vmap(struct msdisp_drm_gem_object *obj)
{
	int page_count;
	int ret;

	if (!obj)
		return -EINVAL;

	if (obj->vmapping)
		return 0;

	if (obj->base.import_attach) {
		/* Always try the exporter's native dma_buf_vmap first regardless of
		 * dmabuf->owner (built-in ARM64 SoC drivers have owner == NULL and
		 * use Write-Combined mappings; nvidia_drm maps vidmem/sysmem with
		 * is_iomem=true). Only fall back to sg_table + page-array vmap when
		 * the exporter lacks .vmap (e.g. amdgpu, nv_dmabuf sysmem). */
		ret = msdisp_drm_gem_try_dma_buf_vmap(obj);
		if (ret == 0)
			return 0;

		ret = msdisp_drm_gem_import_populate_pages(obj);
		if (ret)
			return ret;

		page_count = DIV_ROUND_UP(obj->base.import_attach->dmabuf->size, PAGE_SIZE);
		obj->vmapping = vmap(obj->pages, page_count, VM_MAP, PAGE_KERNEL);
		if (!obj->vmapping)
			return -ENOMEM;

		obj->vmap_is_iomem = false;
		obj->used_dma_buf_vmap = false;
		return 0;
	}

	page_count = DIV_ROUND_UP(obj->base.size, PAGE_SIZE);
	ret = msdisp_drm_pin_pages(obj);
	if (ret)
		return ret;

	obj->vmapping = vmap(obj->pages, page_count, VM_MAP, PAGE_KERNEL);
	if (!obj->vmapping) {
		msdisp_drm_unpin_pages(obj);
		return -ENOMEM;
	}
	obj->vmap_is_iomem = false;
	obj->used_dma_buf_vmap = false;
	return 0;
}

void msdisp_drm_gem_vunmap(struct msdisp_drm_gem_object *obj)
{
	if (!obj || !obj->vmapping)
		return;

	if (obj->used_dma_buf_vmap && obj->base.import_attach) {
#if KERNEL_VERSION(5, 18, 0) <= LINUX_VERSION_CODE
		struct iosys_map map = IOSYS_MAP_INIT_VADDR(NULL);

		if (obj->vmap_is_iomem)
			iosys_map_set_vaddr_iomem(&map, (void __iomem *)obj->vmapping);
		else
			iosys_map_set_vaddr(&map, obj->vmapping);

#if KERNEL_VERSION(6, 2, 0) <= LINUX_VERSION_CODE
		dma_buf_vunmap_unlocked(obj->base.import_attach->dmabuf, &map);
#else
		dma_buf_vunmap(obj->base.import_attach->dmabuf, &map);
#endif

#elif KERNEL_VERSION(5, 11, 0) <= LINUX_VERSION_CODE || defined(EL8)
		struct dma_buf_map map;

		if (obj->vmap_is_iomem)
			dma_buf_map_set_vaddr_iomem(&map, (void __iomem *)obj->vmapping);
		else
			dma_buf_map_set_vaddr(&map, obj->vmapping);

		dma_buf_vunmap(obj->base.import_attach->dmabuf, &map);
#else
		dma_buf_vunmap(obj->base.import_attach->dmabuf, obj->vmapping);
#endif
		obj->vmapping = NULL;
		obj->vmap_is_iomem = false;
		obj->used_dma_buf_vmap = false;
		return;
	}

	vunmap(obj->vmapping);
	obj->vmapping = NULL;
	obj->vmap_is_iomem = false;

	if (!obj->base.import_attach)
		msdisp_drm_unpin_pages(obj);
}

void msdisp_drm_gem_sync_cpu_read(struct msdisp_drm_gem_object *obj)
{
	struct dma_buf_attachment *attach;

	if (!obj)
		return;

	attach = obj->base.import_attach;
	if (!attach || obj->used_dma_buf_vmap)
		return;

#if defined(CONFIG_X86)
	if (obj->pages) {
		drm_clflush_pages(obj->pages,
				  DIV_ROUND_UP(attach->dmabuf->size, PAGE_SIZE));
	}
#else
	if (obj->sg) {
		dma_sync_sg_for_cpu(attach->dev, obj->sg->sgl,
				    obj->sg->orig_nents, DMA_FROM_DEVICE);
	}
#endif
}

void msdisp_drm_gem_free_object(struct drm_gem_object *gem_obj)
{
	struct msdisp_drm_gem_object *obj = to_msdisp_drm_bo(gem_obj);

	if (obj->vmapping)
		msdisp_drm_gem_vunmap(obj);

	if (gem_obj->import_attach)
		drm_prime_gem_destroy(gem_obj, obj->sg);

	if (obj->pages)
		msdisp_drm_gem_put_pages(obj);

	if (gem_obj->dev->vma_offset_manager)
		drm_gem_free_mmap_offset(gem_obj);
#if KERNEL_VERSION(5, 4, 0) <= LINUX_VERSION_CODE || defined(EL8)
	dma_resv_fini(&obj->_resv);
#else
	reservation_object_fini(&obj->_resv);
#endif
	obj->resv = NULL;
	mutex_destroy(&obj->pages_lock);

	/*
	 * The .free callback owns releasing the GEM object and freeing the
	 * driver struct, as drm_gem_shmem_free() does.
	 * drm_gem_object_release() drops the shmem file that
	 * drm_gem_object_init() allocated in msdisp_drm_gem_alloc_object();
	 * without it that inode, its dentry and the kzalloc'd object leak on
	 * every GEM free. It fini's gem_obj->_resv, which is distinct from the
	 * driver's own obj->_resv fini'd above, so there is no double free.
	 */
	drm_gem_object_release(gem_obj);
	kfree(obj);
}

/*
 * the dumb interface doesn't work with the GEM straight MMAP
 * interface, it expects to do MMAP on the drm fd, like normal
 */
int msdisp_drm_gem_mmap_offset(struct drm_file *file,
		  struct drm_device *dev, uint32_t handle, uint64_t *offset)
{
	struct msdisp_drm_gem_object *gobj;
	struct drm_gem_object *obj;
	int ret = 0;

#if LINUX_VERSION_CODE < KERNEL_VERSION(7, 0, 0)
	/* struct_mutex was removed from drm_device in 7.0; GEM has internal locking */
	mutex_lock(&dev->struct_mutex);
#endif
	obj = drm_gem_object_lookup(file, handle);
	if (obj == NULL) {
		ret = -ENOENT;
		goto unlock;
	}
	gobj = to_msdisp_drm_bo(obj);

	ret = msdisp_drm_pin_pages(gobj);
	if (ret)
		goto out;

	ret = drm_gem_create_mmap_offset(obj);
	if (ret)
		goto out;

	*offset = drm_vma_node_offset_addr(&gobj->base.vma_node);

 out:
	drm_gem_object_put(&gobj->base);
 unlock:
#if LINUX_VERSION_CODE < KERNEL_VERSION(7, 0, 0)
	mutex_unlock(&dev->struct_mutex);
#endif
	return ret;
}

#if KERNEL_VERSION(5, 11, 0) <= LINUX_VERSION_CODE || defined(EL8)
static int msdisp_drm_prime_pin(struct drm_gem_object *obj)
{
	struct msdisp_drm_gem_object *bo = to_msdisp_drm_bo(obj);

	return msdisp_drm_pin_pages(bo);
}

static void msdisp_drm_prime_unpin(struct drm_gem_object *obj)
{
	struct msdisp_drm_gem_object *bo = to_msdisp_drm_bo(obj);

	msdisp_drm_unpin_pages(bo);
}
#endif


struct sg_table *msdisp_drm_prime_get_sg_table(struct drm_gem_object *obj)
{
	struct msdisp_drm_gem_object *bo = to_msdisp_drm_bo(obj);
	#if KERNEL_VERSION(5, 10, 0) <= LINUX_VERSION_CODE || defined(EL8)
		return drm_prime_pages_to_sg(obj->dev, bo->pages, bo->base.size >> PAGE_SHIFT);
	#else
		return drm_prime_pages_to_sg(bo->pages, bo->base.size >> PAGE_SHIFT);
	#endif
}

struct drm_gem_object *msdisp_drm_gem_prime_import(struct drm_device *dev,
						   struct dma_buf *dma_buf)
{
	struct dma_buf_attachment *attach;
	struct msdisp_drm_gem_object *obj;
	int ret;

#if KERNEL_VERSION(5, 4, 0) <= LINUX_VERSION_CODE || defined(EL8)
	if (drm_gem_is_prime_exported_dma_buf(dev, dma_buf)) {
		struct drm_gem_object *same_obj = dma_buf->priv;

		if (same_obj->dev == dev) {
			drm_gem_object_get(same_obj);
			return same_obj;
		}
	}
#endif

	attach = dma_buf_attach(dma_buf, dev->dev);
	if (IS_ERR(attach))
		return ERR_CAST(attach);

	get_dma_buf(dma_buf);

	obj = msdisp_drm_gem_alloc_object_internal(dev, dma_buf->size, true);
	if (!obj) {
		dma_buf_detach(dma_buf, attach);
		dma_buf_put(dma_buf);
		return ERR_PTR(-ENOMEM);
	}

	obj->base.import_attach = attach;
#if KERNEL_VERSION(5, 4, 0) <= LINUX_VERSION_CODE || defined(EL8)
	obj->resv = dma_buf->resv;
#endif

	/* Verify CPU readability upfront (either via exporter .vmap or via a
	 * struct-page-backed sg_table). If the buffer is GPU-private without
	 * .vmap or struct pages (e.g. nv_dmabuf CDMM vidmem), fail import here
	 * with -EOPNOTSUPP so Mutter/KWin/wlroots activate their native dumb-buffer
	 * copy path instead of failing silently inside plane_atomic_update. */
	ret = msdisp_drm_gem_vmap(obj);
	if (ret) {
#if LINUX_VERSION_CODE < KERNEL_VERSION(7, 0, 0)
		DRM_DEBUG_PRIME("PRIME import lacks CPU mapping (ret=%d), falling back\n", ret);
#else
		drm_dbg_prime(dev, "PRIME import lacks CPU mapping (ret=%d), falling back\n", ret);
#endif
		msdisp_drm_gem_free_object(&obj->base);
		return ERR_PTR(ret);
	}

	return &obj->base;
}

struct drm_gem_object *msdisp_drm_prime_import_sg_table(struct drm_device *dev,
			   struct dma_buf_attachment *attach,
			   struct sg_table *sg)
{
	struct msdisp_drm_gem_object *obj;
	int npages, ret;

	if (!msdisp_sg_table_has_valid_pages(sg, attach->dmabuf->size))
		return ERR_PTR(-EOPNOTSUPP);

	obj = msdisp_drm_gem_alloc_object_internal(dev, attach->dmabuf->size, true);
	if (!obj)
		return ERR_PTR(-ENOMEM);

	npages = DIV_ROUND_UP(attach->dmabuf->size, PAGE_SIZE);
#if LINUX_VERSION_CODE < KERNEL_VERSION(7, 0, 0)
	DRM_DEBUG_PRIME("Importing %d pages\n", npages);
#else
	drm_dbg_prime(dev, "Importing %d pages\n", npages);
#endif
	obj->pages = kvmalloc_array(npages, sizeof(struct page *), GFP_KERNEL);
	if (!obj->pages) {
		msdisp_drm_gem_free_object(&obj->base);
		return ERR_PTR(-ENOMEM);
	}

#if KERNEL_VERSION(5, 12, 0) <= LINUX_VERSION_CODE || defined(EL8)
	ret = drm_prime_sg_to_page_array(sg, obj->pages, npages);
#else
	ret = drm_prime_sg_to_page_addr_arrays(sg, obj->pages, NULL, npages);
#endif
	if (ret) {
		msdisp_drm_gem_free_object(&obj->base);
		return ERR_PTR(ret);
	}
	obj->sg = sg;

	return &obj->base;
}

