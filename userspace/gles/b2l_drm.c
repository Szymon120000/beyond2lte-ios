/* SPDX-License-Identifier: BSD-2-Clause
 * libdrm for Panfrost on B2LMali: see b2l_drm.h and docs/gpu-compositor.md.
 *
 * What Mesa 25.0's Panfrost needs is small: seven Panfrost ioctls, buffer
 * handles, PRIME import, and sync objects. Jobs run to completion inside the
 * submit, so a sync object is one bit and every wait returns at once.
 *
 * One device per process. A single lock covers the tables; it is not held
 * across a job, so other threads can allocate while the GPU runs.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <xf86drm.h>
#include "drm-uapi/panfrost_drm.h"

#include "b2l_drm.h"
#include "b2l_mali_bo.h"

#define B2L_DRM_HANDLES         (B2L_MALI_BO_MAX_HANDLES + 1)   /* index = handle */
#define B2L_DRM_SYNCOBJS        256
#define B2L_DRM_PRIME_FDS       64
#define B2L_DRM_STATS_EVERY     2000
#define B2L_DRM_EARLY_LINES     12

struct b2l_drm_buffer {
	uint8_t used, import, target;
	uint32_t flags;         /* B2L_BO_* as created */
	uint32_t surface;
	uint64_t va, bytes, backed;
	void *cpu;              /* mapping, or NULL */
	uint32_t maps;          /* mmap calls outstanding on it */
};

static struct {
	pthread_mutex_t lock;
	int fd;                 /* -1: no device */
	struct b2l_drm_backend backend;
	struct b2l_mali_bo_info info;
	struct b2l_drm_buffer buffers[B2L_DRM_HANDLES];
	struct { uint8_t used, signaled; } syncobjs[B2L_DRM_SYNCOBJS];
	struct { int fd; uint32_t surface; uint64_t bytes; } prime[B2L_DRM_PRIME_FDS];
	struct b2l_drm_stats stats;
	int flush_mode;
	char early[B2L_DRM_EARLY_LINES][B2L_MALI_MAX_LOG];      /* logged before there was a device */
	unsigned early_count;
} dev = { .lock = PTHREAD_MUTEX_INITIALIZER, .fd = -1 };

static uint64_t
now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* The IOKit backend can reach the kernel's diag log before the device is
 * open: kB2LMaliBoLog is handled before the client-open check. Host builds
 * link no such function, so the weak reference stays NULL there. Returns
 * nonzero when the line reached the kernel. */
extern int b2l_iokit_early_log(const char *text) __attribute__((weak));

void
b2l_drm_logf(const char *format, ...)
{
	char text[B2L_MALI_MAX_LOG];
	va_list args;

	va_start(args, format);
	vsnprintf(text, sizeof(text), format, args);
	va_end(args);
	if (dev.fd >= 0 && dev.backend.log != NULL) {
		dev.backend.log(dev.backend.ctx, text);
		return;
	}
	/* No device yet: say it here, and send it to the kernel when the backend
	 * can, so a constructor that stops before opening the GPU still leaves a
	 * trace. Only lines that could not be sent are replayed on open. */
	fprintf(stderr, "b2l-gles: %s\n", text);
	if (b2l_iokit_early_log != NULL && b2l_iokit_early_log(text)) {
		return;
	}
	pthread_mutex_lock(&dev.lock);
	if (dev.early_count < B2L_DRM_EARLY_LINES) {
		snprintf(dev.early[dev.early_count++], B2L_MALI_MAX_LOG, "%s", text);
	}
	pthread_mutex_unlock(&dev.lock);
}

int
b2l_drm_open(const struct b2l_drm_backend *backend)
{
	int fd;

	pthread_mutex_lock(&dev.lock);
	if (dev.fd >= 0 || backend == NULL || backend->info == NULL || backend->create == NULL ||
	    backend->destroy == NULL || backend->map == NULL || backend->unmap == NULL || backend->submit == NULL) {
		pthread_mutex_unlock(&dev.lock);
		errno = dev.fd >= 0 ? EBUSY : EINVAL;
		return -1;
	}
	fd = open("/dev/null", O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		pthread_mutex_unlock(&dev.lock);
		return -1;
	}
	memset(dev.buffers, 0, sizeof(dev.buffers));
	memset(dev.syncobjs, 0, sizeof(dev.syncobjs));
	memset(&dev.stats, 0, sizeof(dev.stats));
	for (unsigned i = 0; i < B2L_DRM_PRIME_FDS; i++) {
		dev.prime[i].fd = -1;
	}
	dev.backend = *backend;
	dev.flush_mode = 0;
	if (backend->info(backend->ctx, &dev.info) != 0 || dev.info.abi != B2L_MALI_BO_ABI) {
		close(fd);
		pthread_mutex_unlock(&dev.lock);
		errno = ENODEV;
		return -1;
	}
	dev.fd = fd;
	unsigned early = dev.early_count;
	dev.early_count = 0;
	pthread_mutex_unlock(&dev.lock);
	for (unsigned i = 0; i < early && backend->log != NULL; i++) {
		backend->log(backend->ctx, dev.early[i]);
	}
	return fd;
}

void
b2l_drm_close(int fd)
{
	pthread_mutex_lock(&dev.lock);
	if (fd >= 0 && fd == dev.fd) {
		for (unsigned i = 0; i < B2L_DRM_PRIME_FDS; i++) {
			if (dev.prime[i].fd >= 0) {
				close(dev.prime[i].fd);
				dev.prime[i].fd = -1;
			}
		}
		if (dev.backend.close != NULL) {
			dev.backend.close(dev.backend.ctx);
		}
		close(dev.fd);
		dev.fd = -1;
	}
	pthread_mutex_unlock(&dev.lock);
}

int
b2l_drm_is_device(int fd)
{
	return fd >= 0 && fd == dev.fd;
}

const struct b2l_mali_bo_info *
b2l_drm_info(int fd)
{
	return b2l_drm_is_device(fd) ? &dev.info : NULL;
}

void
b2l_drm_set_flush_mode(int fd, int mode)
{
	if (b2l_drm_is_device(fd)) {
		dev.flush_mode = mode;
	}
}

void
b2l_drm_get_stats(int fd, struct b2l_drm_stats *stats)
{
	memset(stats, 0, sizeof(*stats));
	if (!b2l_drm_is_device(fd)) {
		return;
	}
	pthread_mutex_lock(&dev.lock);
	*stats = dev.stats;
	for (unsigned h = 1; h < B2L_DRM_HANDLES; h++) {
		const struct b2l_drm_buffer *b = &dev.buffers[h];

		if (!b->used) {
			continue;
		}
		if (b->import) {
			stats->imports++;
			continue;
		}
		stats->buffers++;
		stats->buffer_bytes += b->backed;
		if (b->cpu != NULL) {
			stats->mapped++;
			stats->mapped_bytes += b->backed;
		}
	}
	for (unsigned i = 1; i < B2L_DRM_SYNCOBJS; i++) {
		stats->syncobjs += dev.syncobjs[i].used;
	}
	pthread_mutex_unlock(&dev.lock);
}

/* With the lock held. */
static struct b2l_drm_buffer *
buffer_for(uint32_t handle)
{
	if (handle == 0 || handle >= B2L_DRM_HANDLES || !dev.buffers[handle].used) {
		return NULL;
	}
	return &dev.buffers[handle];
}

static int
fail(int error)
{
	errno = error;
	return -1;
}

static int
param(const struct b2l_mali_bo_info *info, uint32_t which, uint64_t *value)
{
	switch (which) {
	case DRM_PANFROST_PARAM_GPU_PROD_ID:            *value = info->gpu_id >> 16; break;
	case DRM_PANFROST_PARAM_GPU_REVISION:           *value = info->gpu_id & 0xffff; break;
	case DRM_PANFROST_PARAM_SHADER_PRESENT:         *value = info->shader_present; break;
	case DRM_PANFROST_PARAM_TILER_PRESENT:          *value = info->tiler_present; break;
	case DRM_PANFROST_PARAM_L2_PRESENT:             *value = info->l2_present; break;
	case DRM_PANFROST_PARAM_STACK_PRESENT:          *value = 0; break;
	case DRM_PANFROST_PARAM_AS_PRESENT:             *value = info->as_present; break;
	case DRM_PANFROST_PARAM_JS_PRESENT:             *value = info->js_present; break;
	case DRM_PANFROST_PARAM_L2_FEATURES:            *value = info->l2_features; break;
	case DRM_PANFROST_PARAM_CORE_FEATURES:          *value = info->core_features; break;
	case DRM_PANFROST_PARAM_TILER_FEATURES:         *value = info->tiler_features; break;
	case DRM_PANFROST_PARAM_MEM_FEATURES:           *value = info->mem_features; break;
	case DRM_PANFROST_PARAM_MMU_FEATURES:           *value = info->mmu_features; break;
	case DRM_PANFROST_PARAM_THREAD_FEATURES:        *value = info->thread_features; break;
	case DRM_PANFROST_PARAM_MAX_THREADS:            *value = info->thread_max_threads; break;
	case DRM_PANFROST_PARAM_THREAD_MAX_WORKGROUP_SZ: *value = info->thread_max_workgroup_size; break;
	case DRM_PANFROST_PARAM_THREAD_MAX_BARRIER_SZ:  *value = info->thread_max_barrier_size; break;
	case DRM_PANFROST_PARAM_COHERENCY_FEATURES:     *value = info->coherency_features; break;
	case DRM_PANFROST_PARAM_AFBC_FEATURES:          *value = info->afbc_features; break;
	case DRM_PANFROST_PARAM_THREAD_TLS_ALLOC:       *value = info->thread_tls_alloc; break;
	case DRM_PANFROST_PARAM_NR_CORE_GROUPS:         *value = 1; break;
	default:
		if (which >= DRM_PANFROST_PARAM_TEXTURE_FEATURES0 && which <= DRM_PANFROST_PARAM_TEXTURE_FEATURES3) {
			*value = info->texture_features[which - DRM_PANFROST_PARAM_TEXTURE_FEATURES0];
		} else if (which >= DRM_PANFROST_PARAM_JS_FEATURES0 && which <= DRM_PANFROST_PARAM_JS_FEATURES15) {
			*value = info->js_features[which - DRM_PANFROST_PARAM_JS_FEATURES0];
		} else {
			return EINVAL;
		}
	}
	return 0;
}

static int
create_bo(struct drm_panfrost_create_bo *req)
{
	uint32_t flags = 0, handle = 0;
	uint64_t va = 0, backed = 0;
	int error;

	if (req->flags & ~(uint32_t)(PANFROST_BO_NOEXEC | PANFROST_BO_HEAP) || req->size == 0) {
		return fail(EINVAL);
	}
	if (!(req->flags & PANFROST_BO_NOEXEC)) {
		flags |= B2L_BO_EXEC;
	}
	if (req->flags & PANFROST_BO_HEAP) {
		flags |= B2L_BO_HEAP;
	}
	error = dev.backend.create(dev.backend.ctx, req->size, flags, &handle, &va, &backed);
	if (error) {
		return fail(error);
	}
	if (handle == 0 || handle >= B2L_DRM_HANDLES) {
		dev.backend.destroy(dev.backend.ctx, handle);
		return fail(ENOSPC);
	}
	pthread_mutex_lock(&dev.lock);
	struct b2l_drm_buffer *b = &dev.buffers[handle];
	memset(b, 0, sizeof(*b));
	b->used = 1;
	b->flags = flags;
	b->va = va;
	b->bytes = (req->size + 4095) & ~4095u;
	b->backed = backed;
	pthread_mutex_unlock(&dev.lock);
	req->size = (uint32_t)((req->size + 4095) & ~4095u);
	req->handle = handle;
	req->offset = va;
	return 0;
}

/* Clean what the CPU may have written into the buffers a job reads. Returns
 * the bytes cleaned. Called without the lock: the ranges are stable while
 * Mesa holds the buffers for the job. */
static uint64_t
flush_for_job(const uint32_t *handles, uint32_t count)
{
	uint64_t bytes = 0;

	if (dev.flush_mode != 0 || dev.backend.flush == NULL) {
		return 0;
	}
	for (uint32_t i = 0; i < count; i++) {
		void *cpu = NULL;
		uint64_t length = 0;

		pthread_mutex_lock(&dev.lock);
		const struct b2l_drm_buffer *b = buffer_for(handles[i]);
		if (b != NULL && !b->import && b->cpu != NULL) {
			cpu = b->cpu;
			length = b->backed;
		}
		pthread_mutex_unlock(&dev.lock);
		if (cpu != NULL) {
			dev.backend.flush(dev.backend.ctx, cpu, length);
			bytes += length;
		}
	}
	return bytes;
}

static int
submit(struct drm_panfrost_submit *req)
{
	const uint32_t *handles = (const uint32_t *)(uintptr_t)req->bo_handles;
	uint32_t status = 0, flags = (req->requirements & PANFROST_JD_REQ_FS) ? B2L_MALI_BO_FRAGMENT : 0;
	uint64_t number = 0;

	if (req->bo_handle_count > B2L_MALI_BO_MAX_HANDLES || (req->bo_handle_count && handles == NULL)) {
		return fail(EINVAL);
	}
	pthread_mutex_lock(&dev.lock);
	for (uint32_t i = 0; i < req->bo_handle_count; i++) {
		if (buffer_for(handles[i]) == NULL) {
			pthread_mutex_unlock(&dev.lock);
			return fail(ENOENT);
		}
	}
	if (req->out_sync != 0 && (req->out_sync >= B2L_DRM_SYNCOBJS || !dev.syncobjs[req->out_sync].used)) {
		pthread_mutex_unlock(&dev.lock);
		return fail(ENOENT);
	}
	if (req->out_sync != 0) {
		dev.syncobjs[req->out_sync].signaled = 0;
	}
	pthread_mutex_unlock(&dev.lock);

	/* in_syncs name jobs that have already finished: nothing to wait for. */
	uint64_t begin = now_ns();
	uint64_t flushed = flush_for_job(handles, req->bo_handle_count);
	uint64_t middle = now_ns();
	int error = dev.backend.submit(dev.backend.ctx, req->jc, flags, handles, req->bo_handle_count, &status, &number);
	uint64_t end = now_ns();

	pthread_mutex_lock(&dev.lock);
	if (req->out_sync != 0 && req->out_sync < B2L_DRM_SYNCOBJS) {
		dev.syncobjs[req->out_sync].signaled = 1;
	}
	dev.stats.submits++;
	dev.stats.flushed_bytes += flushed;
	dev.stats.flush_ns += middle - begin;
	dev.stats.submit_ns += end - middle;
	int report = 0;
	if (error || status != B2L_MALI_STATUS_DONE) {
		report = dev.stats.failed++ < 32;
	}
	uint64_t submits = dev.stats.submits;
	struct b2l_drm_stats s = dev.stats;
	pthread_mutex_unlock(&dev.lock);

	if (report) {
		b2l_drm_logf("drm: job %llu at 0x%llx (%s, %u buffers) error %d status 0x%x",
		    (unsigned long long)number, (unsigned long long)req->jc, flags ? "fragment" : "vertex/tiler",
		    req->bo_handle_count, error, status);
	}
	if (submits % B2L_DRM_STATS_EVERY == 0) {
		b2l_drm_logf("drm: %llu submits, %llu failed, cleaned %llu MiB in %llu ms, in the kernel %llu ms",
		    (unsigned long long)s.submits, (unsigned long long)s.failed,
		    (unsigned long long)(s.flushed_bytes >> 20), (unsigned long long)(s.flush_ns / 1000000),
		    (unsigned long long)(s.submit_ns / 1000000));
	}
	/* As on Linux, a job that faults is not a failed submit: the frame is
	 * wrong and the next one goes ahead. Only a refused submit is an error. */
	return error ? fail(error) : 0;
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
	if (!b2l_drm_is_device(fd) || arg == NULL) {
		return fail(EBADF);
	}
	switch (request) {
	case DRM_IOCTL_PANFROST_GET_PARAM: {
		struct drm_panfrost_get_param *req = arg;
		uint64_t value = 0;
		int error = param(&dev.info, req->param, &value);

		if (error) {
			return fail(error);
		}
		req->value = value;
		return 0;
	}
	case DRM_IOCTL_PANFROST_CREATE_BO:
		return create_bo(arg);
	case DRM_IOCTL_PANFROST_GET_BO_OFFSET: {
		struct drm_panfrost_get_bo_offset *req = arg;

		pthread_mutex_lock(&dev.lock);
		const struct b2l_drm_buffer *b = buffer_for(req->handle);
		uint64_t va = b != NULL ? b->va : 0;
		pthread_mutex_unlock(&dev.lock);
		if (b == NULL) {
			return fail(ENOENT);
		}
		req->offset = va;
		return 0;
	}
	case DRM_IOCTL_PANFROST_MMAP_BO: {
		struct drm_panfrost_mmap_bo *req = arg;

		pthread_mutex_lock(&dev.lock);
		const struct b2l_drm_buffer *b = buffer_for(req->handle);
		int ok = b != NULL && !b->import && req->flags == 0;
		pthread_mutex_unlock(&dev.lock);
		if (!ok) {
			return fail(b == NULL ? ENOENT : EINVAL);
		}
		/* The "offset" b2l_drm_mmap() turns back into the handle. */
		req->offset = (uint64_t)req->handle << 12;
		return 0;
	}
	case DRM_IOCTL_PANFROST_WAIT_BO: {
		struct drm_panfrost_wait_bo *req = arg;

		pthread_mutex_lock(&dev.lock);
		int known = buffer_for(req->handle) != NULL;
		pthread_mutex_unlock(&dev.lock);
		return known ? 0 : fail(ENOENT);        /* nothing is ever still running */
	}
	case DRM_IOCTL_PANFROST_MADVISE: {
		struct drm_panfrost_madvise *req = arg;

		req->retained = 1;                      /* nothing is ever purged */
		return 0;
	}
	case DRM_IOCTL_PANFROST_SUBMIT:
		return submit(arg);
	default:
		return fail(ENOTTY);
	}
}

void *
b2l_drm_mmap(void *address, size_t length, int prot, int flags, int fd, long long offset)
{
	if (!b2l_drm_is_device(fd)) {
		return mmap(address, length, prot, flags, fd, (off_t)offset);
	}
	uint32_t handle = (uint32_t)((uint64_t)offset >> 12);
	void *cpu = NULL;

	pthread_mutex_lock(&dev.lock);
	struct b2l_drm_buffer *b = buffer_for(handle);
	if (b == NULL || b->import || ((uint64_t)offset & 4095) || length > b->bytes) {
		pthread_mutex_unlock(&dev.lock);
		errno = EINVAL;
		return MAP_FAILED;
	}
	if (b->cpu == NULL) {
		b->cpu = dev.backend.map(dev.backend.ctx, handle, b->backed);
	}
	if (b->cpu != NULL) {
		b->maps++;
		cpu = b->cpu;
	}
	pthread_mutex_unlock(&dev.lock);
	if (cpu == NULL) {
		errno = ENOMEM;
		return MAP_FAILED;
	}
	return cpu;
}

int
b2l_drm_munmap(void *address, size_t length)
{
	if (dev.fd >= 0 && address != NULL) {
		pthread_mutex_lock(&dev.lock);
		for (unsigned h = 1; h < B2L_DRM_HANDLES; h++) {
			struct b2l_drm_buffer *b = &dev.buffers[h];

			if (b->used && b->cpu == address) {
				if (--b->maps == 0) {
					dev.backend.unmap(dev.backend.ctx, h, b->cpu, b->backed);
					b->cpu = NULL;
				}
				pthread_mutex_unlock(&dev.lock);
				return 0;
			}
		}
		pthread_mutex_unlock(&dev.lock);
	}
	return munmap(address, length);
}

int
drmCloseBufferHandle(int fd, uint32_t handle)
{
	if (!b2l_drm_is_device(fd)) {
		return fail(EBADF);
	}
	pthread_mutex_lock(&dev.lock);
	struct b2l_drm_buffer *b = buffer_for(handle);
	if (b == NULL) {
		pthread_mutex_unlock(&dev.lock);
		return fail(ENOENT);
	}
	if (b->cpu != NULL) {
		dev.backend.unmap(dev.backend.ctx, handle, b->cpu, b->backed);
	}
	memset(b, 0, sizeof(*b));
	pthread_mutex_unlock(&dev.lock);
	int error = dev.backend.destroy(dev.backend.ctx, handle);
	return error ? fail(error) : 0;
}

int
b2l_drm_surface_fd(int fd, uint32_t surface)
{
	if (!b2l_drm_is_device(fd) || surface == 0) {
		return fail(EINVAL);
	}
	int prime = open("/dev/null", O_RDONLY | O_CLOEXEC);
	if (prime < 0) {
		return -1;
	}
	pthread_mutex_lock(&dev.lock);
	for (unsigned i = 0; i < B2L_DRM_PRIME_FDS; i++) {
		if (dev.prime[i].fd < 0) {
			dev.prime[i].fd = prime;
			dev.prime[i].surface = surface;
			dev.prime[i].bytes = 0;
			pthread_mutex_unlock(&dev.lock);
			return prime;
		}
	}
	pthread_mutex_unlock(&dev.lock);
	close(prime);
	return fail(EMFILE);
}

void
b2l_drm_surface_fd_close(int prime_fd)
{
	if (prime_fd < 0) {
		return;
	}
	pthread_mutex_lock(&dev.lock);
	for (unsigned i = 0; i < B2L_DRM_PRIME_FDS; i++) {
		if (dev.prime[i].fd == prime_fd) {
			dev.prime[i].fd = -1;
			close(prime_fd);
			break;
		}
	}
	pthread_mutex_unlock(&dev.lock);
}

int
drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle)
{
	uint32_t surface = 0, imported = 0;
	uint64_t va = 0, bytes = 0;

	if (!b2l_drm_is_device(fd) || handle == NULL || dev.backend.import == NULL) {
		return fail(EINVAL);
	}
	pthread_mutex_lock(&dev.lock);
	for (unsigned i = 0; i < B2L_DRM_PRIME_FDS; i++) {
		if (dev.prime[i].fd == prime_fd && prime_fd >= 0) {
			surface = dev.prime[i].surface;
		}
	}
	pthread_mutex_unlock(&dev.lock);
	if (surface == 0) {
		return fail(EBADF);
	}
	int error = dev.backend.import(dev.backend.ctx, surface, &imported, &va, &bytes);
	if (error) {
		return fail(error);
	}
	if (imported == 0 || imported >= B2L_DRM_HANDLES) {
		return fail(ENOSPC);
	}
	pthread_mutex_lock(&dev.lock);
	struct b2l_drm_buffer *b = &dev.buffers[imported];
	if (!b->used) {         /* else: still imported, the same handle again */
		memset(b, 0, sizeof(*b));
		b->used = b->import = 1;
		b->surface = surface;
		b->va = va;
		b->bytes = b->backed = bytes;
	}
	for (unsigned i = 0; i < B2L_DRM_PRIME_FDS; i++) {
		if (dev.prime[i].fd == prime_fd) {
			dev.prime[i].bytes = bytes;
		}
	}
	pthread_mutex_unlock(&dev.lock);
	*handle = imported;
	return 0;
}

/* What Mesa asks a dma-buf with lseek(): how large the buffer is. Known
 * once the descriptor's surface has been imported; 0 before, or for a
 * descriptor that is not one of ours. */
size_t
b2l_drm_prime_size(int prime_fd)
{
	size_t bytes = 0;

	pthread_mutex_lock(&dev.lock);
	for (unsigned i = 0; i < B2L_DRM_PRIME_FDS; i++) {
		if (dev.prime[i].fd == prime_fd && prime_fd >= 0) {
			bytes = (size_t)dev.prime[i].bytes;
		}
	}
	pthread_mutex_unlock(&dev.lock);
	return bytes;
}

int
b2l_drm_surface_set_target(int fd, uint32_t surface, int target)
{
	uint32_t handle = 0;

	if (!b2l_drm_is_device(fd)) {
		return EBADF;
	}
	pthread_mutex_lock(&dev.lock);
	for (unsigned h = 1; h < B2L_DRM_HANDLES; h++) {
		struct b2l_drm_buffer *b = &dev.buffers[h];

		if (b->used && b->import && b->surface == surface) {
			if (b->target != (target != 0)) {
				b->target = target != 0;
				handle = h;
			}
			pthread_mutex_unlock(&dev.lock);
			if (handle != 0 && dev.backend.set_flags != NULL) {
				return dev.backend.set_flags(dev.backend.ctx, handle, target ? B2L_BO_TARGET : 0);
			}
			return 0;
		}
	}
	pthread_mutex_unlock(&dev.lock);
	return ENOENT;
}

/* Exporting one of our buffers to another process is not something this
 * device can do, and nothing in the compositor asks for it. */
int
drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd)
{
	(void)fd; (void)handle; (void)flags; (void)prime_fd;
	return fail(ENOSYS);
}

drmVersionPtr
drmGetVersion(int fd)
{
	static const char name[] = "panfrost", date[] = "20261122", desc[] = "B2LMali buffer-object client";
	drmVersionPtr v;

	if (!b2l_drm_is_device(fd) || (v = calloc(1, sizeof(*v))) == NULL) {
		return NULL;
	}
	/* 1.2: heap and no-execute flags and madvise, as the kernel side has;
	 * not 1.3, whose timestamp parameters it has not. */
	v->version_major = 1;
	v->version_minor = 2;
	v->version_patchlevel = 0;
	v->name = strdup(name);
	v->name_len = (int)strlen(name);
	v->date = strdup(date);
	v->date_len = (int)strlen(date);
	v->desc = strdup(desc);
	v->desc_len = (int)strlen(desc);
	return v;
}

void
drmFreeVersion(drmVersionPtr v)
{
	if (v != NULL) {
		free(v->name);
		free(v->date);
		free(v->desc);
		free(v);
	}
}

/*
 * Sync objects: handles 1..255, one bit each. A sync file is a descriptor on
 * /dev/null; whatever it stood for has finished by the time anyone holds it.
 */
int
drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
	if (!b2l_drm_is_device(fd) || handle == NULL) {
		return fail(EINVAL);
	}
	pthread_mutex_lock(&dev.lock);
	for (uint32_t i = 1; i < B2L_DRM_SYNCOBJS; i++) {
		if (!dev.syncobjs[i].used) {
			dev.syncobjs[i].used = 1;
			dev.syncobjs[i].signaled = (flags & DRM_SYNCOBJ_CREATE_SIGNALED) != 0;
			pthread_mutex_unlock(&dev.lock);
			*handle = i;
			return 0;
		}
	}
	pthread_mutex_unlock(&dev.lock);
	return fail(ENOMEM);
}

static int
syncobj_op(int fd, uint32_t handle, int op)
{
	int result = 0;

	if (!b2l_drm_is_device(fd)) {
		return fail(EBADF);
	}
	pthread_mutex_lock(&dev.lock);
	if (handle == 0 || handle >= B2L_DRM_SYNCOBJS || !dev.syncobjs[handle].used) {
		result = ENOENT;
	} else if (op == 0) {
		dev.syncobjs[handle].used = 0;
	} else if (op == 1) {
		dev.syncobjs[handle].signaled = 1;
	} else if (op == 2) {
		dev.syncobjs[handle].signaled = 0;
	} else if (!dev.syncobjs[handle].signaled) {
		result = ETIME;
	}
	pthread_mutex_unlock(&dev.lock);
	return result ? fail(result) : 0;
}

int
drmSyncobjDestroy(int fd, uint32_t handle)
{
	return syncobj_op(fd, handle, 0);
}

int
drmSyncobjReset(int fd, const uint32_t *handles, uint32_t count)
{
	for (uint32_t i = 0; i < count; i++) {
		if (syncobj_op(fd, handles[i], 2)) {
			return -1;
		}
	}
	return 0;
}

int
drmSyncobjWait(int fd, uint32_t *handles, unsigned count, int64_t timeout, unsigned flags, uint32_t *first)
{
	int any = 0;

	(void)timeout;
	for (unsigned i = 0; i < count; i++) {
		if (syncobj_op(fd, handles[i], 3) == 0) {
			if (!any && first != NULL) {
				*first = i;
			}
			any = 1;
		} else if (errno != ETIME) {
			return -1;
		} else if (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) {
			/* Unsignaled means never submitted: no wait can end it. */
			return fail(ETIME);
		}
	}
	return any || count == 0 ? 0 : fail(ETIME);
}

int
drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned count, int64_t timeout,
    unsigned flags, uint32_t *first)
{
	(void)points;
	return drmSyncobjWait(fd, handles, count, timeout, flags, first);
}

int
drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file)
{
	if (syncobj_op(fd, handle, 3) != 0 && errno == ENOENT) {
		return -1;
	}
	*sync_file = open("/dev/null", O_RDONLY | O_CLOEXEC);
	return *sync_file < 0 ? -1 : 0;
}

int
drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file)
{
	(void)sync_file;
	return syncobj_op(fd, handle, 1);
}

int
drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle)
{
	(void)obj_fd;
	return drmSyncobjCreate(fd, DRM_SYNCOBJ_CREATE_SIGNALED, handle);
}

int
drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd)
{
	return drmSyncobjExportSyncFile(fd, handle, obj_fd);
}

int
drmSyncobjTransfer(int fd, uint32_t dst, uint64_t dst_point, uint32_t src, uint64_t src_point, uint32_t flags)
{
	(void)dst_point; (void)src_point; (void)flags;
	if (syncobj_op(fd, src, 3) == 0) {
		return syncobj_op(fd, dst, 1);
	}
	return errno == ETIME ? syncobj_op(fd, dst, 2) : -1;
}
