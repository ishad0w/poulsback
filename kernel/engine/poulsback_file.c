// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors

#include "poulsback_bo.h"
#include "poulsback_file.h"
#include "poulsback_engine.h"
#include "poulsback_errsite.h"
#include "poulsback_gpu.h"
#include "poulsback_debug.h"
#include "poulsback_vm.h"

#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <linux/atomic.h>
#include <linux/bug.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>

static atomic_t file_ids;

struct poulsback_file {
	struct poulsback_vm *vm;
	struct poulsback_exec_file *exec;
	struct poulsback_video_file *video;
	struct poulsback_code_page code;
	u32 id;
	pid_t client; /* who created a context last; DRI3's opener is the server */
};

int poulsback_file_open(struct drm_device *dev, struct drm_file *file)
{
	struct poulsback_file *pf;
	if (WARN_ON(file->driver_priv))
		return POULSBACK_ERRSITE(-EINVAL);
	pf = kzalloc(sizeof(*pf), GFP_KERNEL);
	if (!pf)
		return -ENOMEM;
	pf->vm = poulsback_vm_create(poulsback_sgx_gpu(dev));
	pf->exec = poulsback_exec_file_create();
	if (!pf->vm || !pf->exec) {
		poulsback_exec_file_destroy(pf->exec);
		poulsback_vm_put(pf->vm);
		kfree(pf);
		return -ENOMEM;
	}
	mutex_init(&pf->code.lock);
	pf->id = atomic_inc_return(&file_ids);
	file->driver_priv = pf;
	if (poulsback_debug_on(POULSBACK_DEBUG_MMU))
		pr_debug("poulsback: %s file=%px vm=%px pid=%d\n", __func__, file, pf->vm,
			 pid_nr(file->pid));
	return 0;
}

void poulsback_file_close(struct drm_device *dev, struct drm_file *file)
{
	struct poulsback_file *pf = file->driver_priv;
	if (!pf)
		return;
	/* The video entity goes before driver_priv and the address space. */
	poulsback_video_file_close(file);
	file->driver_priv = NULL;
	poulsback_exec_file_destroy(pf->exec);
	poulsback_vm_put(pf->vm);
	mutex_destroy(&pf->code.lock);
	kfree(pf->code.words);
	kfree(pf);
}

struct poulsback_vm *poulsback_file_vm(struct drm_file *file)
{
	struct poulsback_file *pf = file ? file->driver_priv : NULL;
	return pf ? pf->vm : NULL;
}

struct poulsback_exec_file *poulsback_file_exec(struct drm_file *file)
{
	struct poulsback_file *pf = file ? file->driver_priv : NULL;
	return pf ? pf->exec : NULL;
}

struct poulsback_code_page *poulsback_file_code_page(struct drm_file *file)
{
	struct poulsback_file *pf = file->driver_priv;
	return &pf->code;
}

struct poulsback_video_file *poulsback_file_video(struct drm_file *file)
{
	struct poulsback_file *pf = file ? file->driver_priv : NULL;
	return pf ? READ_ONCE(pf->video) : NULL;
}

void poulsback_file_set_video(struct drm_file *file, struct poulsback_video_file *video)
{
	struct poulsback_file *pf = file ? file->driver_priv : NULL;
	if (pf)
		WRITE_ONCE(pf->video, video);
}

u32 poulsback_file_id(struct drm_file *file)
{
	const struct poulsback_file *pf = file->driver_priv;
	return pf->id;
}

void poulsback_file_note_client(struct drm_file *file)
{
	struct poulsback_file *pf = file->driver_priv;
	WRITE_ONCE(pf->client, task_tgid_vnr(current));
}

/* The DRM file list keeps each file and its driver_priv through its entry. */
void poulsback_file_metrics(struct seq_file *m, struct drm_device *dev)
{
	struct drm_file *file;
	mutex_lock(&dev->filelist_mutex);
	list_for_each_entry(file, &dev->filelist, lhead)
	{
		struct poulsback_file *pf = file->driver_priv;
		char comm[TASK_COMM_LEN] = "";
		struct task_struct *task;
		u32 objects, pinned, queued3d, queued2d;
		pid_t pid = READ_ONCE(pf->client);
		u64 bytes;
		rcu_read_lock();
		if (!pid)
			pid = pid_vnr(file->pid);
		task = pid_task(find_vpid(pid), PIDTYPE_PID);
		if (task)
			strscpy(comm, task->comm, sizeof(comm));
		rcu_read_unlock();
		poulsback_bo_file_usage(file, &bytes, &objects, &pinned);
		poulsback_exec_file_queued(pf->exec, &queued3d, &queued2d);
		seq_printf(m,
			   "client.%u.pid %d\nclient.%u.comm %s\nclient.%u.bo_bytes %llu\n"
			   "client.%u.bo_objects %u\nclient.%u.display_pinned_pages %u\n"
			   "client.%u.queued_3d %u\nclient.%u.queued_2d %u\n",
			   pf->id, pid, pf->id, comm, pf->id, bytes, pf->id, objects, pf->id,
			   pinned, pf->id, queued3d, pf->id, queued2d);
	}
	mutex_unlock(&dev->filelist_mutex);
}
