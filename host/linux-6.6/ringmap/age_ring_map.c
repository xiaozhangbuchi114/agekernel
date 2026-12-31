// SPDX-License-Identifier: GPL-2.0
/*
 * age_ring_map (Linux 6.6) - map the Arrogance IPC window into one privileged
 * userspace process.
 *
 * Matches host/linux-6.12/ringmap/age_ring_map.c while adding compile-time and
 * module-parameter overrides for platform IPC window addresses on Linux 6.6 /
 * Android 15 GKI devices (e.g. Lenovo Legion Tab Y700 Gen 4 / tb322fc).
 */
#include <linux/atomic.h>
#include <linux/capability.h>
#include <linux/cdev.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kobject.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/version.h>
#include <linux/moduleparam.h>

#ifndef AGE_IPC_PHYS
#define AGE_IPC_PHYS 0xAF000000ULL
#endif

#ifndef AGE_IPC_SIZE
#define AGE_IPC_SIZE (12ULL * 1024ULL * 1024ULL)
#endif

#ifndef AGE_RING_MAJOR
#define AGE_RING_MAJOR 233
#endif

#ifndef AGE_RING_MINOR
#define AGE_RING_MINOR 0
#endif

#ifndef AGE_RING_NAME
#define AGE_RING_NAME "msm_smem"
#endif

static unsigned long long ipc_phys = AGE_IPC_PHYS;
module_param(ipc_phys, ullong, 0400);
MODULE_PARM_DESC(ipc_phys, "Physical base address of the AGE IPC window");

static unsigned long long ipc_size = AGE_IPC_SIZE;
module_param(ipc_size, ullong, 0400);
MODULE_PARM_DESC(ipc_size, "Size in bytes of the AGE IPC window");

static unsigned int major = AGE_RING_MAJOR;
module_param(major, uint, 0400);
MODULE_PARM_DESC(major, "Character device major number");

static bool hide = true;
module_param(hide, bool, 0400);
MODULE_PARM_DESC(hide, "Hide module from /sys/module and /proc/modules on load");

static atomic_t age_ring_opened = ATOMIC_INIT(0);

static int age_ring_open(struct inode *inode, struct file *file)
{
	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;
	if (atomic_cmpxchg(&age_ring_opened, 0, 1) != 0)
		return -EBUSY;
	return 0;
}

static int age_ring_release(struct inode *inode, struct file *file)
{
	atomic_set(&age_ring_opened, 0);
	return 0;
}

static int age_ring_mmap(struct file *file, struct vm_area_struct *vma)
{
	unsigned long length = vma->vm_end - vma->vm_start;
	unsigned long offset = vma->vm_pgoff << PAGE_SHIFT;

	if (!length || offset > ipc_size || length > ipc_size - offset)
		return -EINVAL;
	if (vma->vm_flags & VM_EXEC)
		return -EPERM;

	#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP | VM_DONTCOPY);
	#else
	vma->vm_flags |= VM_DONTEXPAND | VM_DONTDUMP | VM_DONTCOPY;
	#endif
	if (remap_pfn_range(vma, vma->vm_start,
			    (ipc_phys >> PAGE_SHIFT) + vma->vm_pgoff,
			    length, vma->vm_page_prot))
		return -EAGAIN;
	return 0;
}

static const struct file_operations age_ring_fops = {
	.owner = THIS_MODULE,
	.open = age_ring_open,
	.release = age_ring_release,
	.mmap = age_ring_mmap,
};

static dev_t age_ring_dev;
static struct cdev age_ring_cdev;

static void age_ring_hide(void)
{
	/* Match paradise: remove only the module kobject from /sys/module. */
	kobject_del(&THIS_MODULE->mkobj.kobj);
}

static int __init age_ring_init(void)
{
	int status;

	if (!ipc_phys || !ipc_size || (ipc_phys & ~PAGE_MASK) ||
	    (ipc_size & ~PAGE_MASK))
		return -EINVAL;

	status = register_chrdev_region(MKDEV(major, AGE_RING_MINOR), 1,
					AGE_RING_NAME);
	if (status)
		return status;
	cdev_init(&age_ring_cdev, &age_ring_fops);
	age_ring_cdev.owner = THIS_MODULE;
	status = cdev_add(&age_ring_cdev, MKDEV(major, AGE_RING_MINOR), 1);
	if (status) {
		unregister_chrdev_region(MKDEV(major, AGE_RING_MINOR), 1);
		return status;
	}
	age_ring_dev = MKDEV(major, AGE_RING_MINOR);
	if (hide)
		age_ring_hide();
	return 0;
}

static void __exit age_ring_exit(void)
{
	cdev_del(&age_ring_cdev);
	unregister_chrdev_region(age_ring_dev, 1);
}

module_init(age_ring_init);
module_exit(age_ring_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Arrogance IPC window mapping (Linux 6.6)");
