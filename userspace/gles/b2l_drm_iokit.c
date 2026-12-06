/* SPDX-License-Identifier: BSD-2-Clause
 * b2l_drm.h's backend on the phone: the B2LMali buffer-object client
 * (user client type 1, xnu-overlay/iokit/Kernel/arm/b2l_mali_uapi.h).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "b2l_drm.h"

typedef mach_port_t io_object_t, io_service_t, io_connect_t;
extern const mach_port_t kIOMainPortDefault;
extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern io_service_t IOServiceGetMatchingService(mach_port_t port, CFDictionaryRef matching);
extern kern_return_t IOServiceOpen(io_service_t service, task_port_t task, uint32_t type, io_connect_t *connect);
extern kern_return_t IOServiceClose(io_connect_t connect);
extern kern_return_t IOObjectRelease(io_object_t object);
extern kern_return_t IOConnectCallMethod(io_connect_t c, uint32_t selector, const uint64_t *in, uint32_t in_count,
    const void *struct_in, size_t struct_in_size, uint64_t *out, uint32_t *out_count, void *struct_out, size_t *struct_out_size);
extern kern_return_t IOConnectMapMemory64(io_connect_t c, uint32_t type, task_port_t task, mach_vm_address_t *address,
    mach_vm_size_t *size, uint32_t options);
extern kern_return_t IOConnectUnmapMemory64(io_connect_t c, uint32_t type, task_port_t task, mach_vm_address_t address);

#define B2L_IOKIT_WAIT_SECONDS  20      /* for the service: its self-test runs 30 s after boot */
#define kIOMapAnywhere          1u

static io_connect_t connection = MACH_PORT_NULL;

/* IOReturn to errno, as far as callers tell them apart. */
static int
to_errno(kern_return_t kr)
{
	switch ((uint32_t)kr) {
	case 0:                 return 0;
	case 0xe00002bd:        return ENOMEM;  /* kIOReturnNoMemory */
	case 0xe00002be:        return ENFILE;  /* kIOReturnNoResources */
	case 0xe00002db:        return ENOSPC;  /* kIOReturnNoSpace */
	case 0xe00002f0:        return ENOENT;  /* kIOReturnNotFound */
	case 0xe00002c2:        return EINVAL;  /* kIOReturnBadArgument */
	case 0xe00002c5:        return EBUSY;   /* kIOReturnExclusiveAccess */
	case 0xe00002c7:        return ENOTSUP; /* kIOReturnUnsupported */
	case 0xe00002d8:        return EAGAIN;  /* kIOReturnNotReady */
	default:                return EIO;
	}
}

static int
iokit_info(void *ctx, struct b2l_mali_bo_info *info)
{
	size_t size = sizeof(*info);

	(void)ctx;
	return to_errno(IOConnectCallMethod(connection, kB2LMaliBoInfo, NULL, 0, NULL, 0, NULL, NULL, info, &size));
}

static int
iokit_create(void *ctx, uint64_t bytes, uint32_t flags, uint32_t *handle, uint64_t *va, uint64_t *backed)
{
	uint64_t in[2] = { bytes, flags }, out[3] = { 0, 0, 0 };
	uint32_t count = 3;

	(void)ctx;
	kern_return_t kr = IOConnectCallMethod(connection, kB2LMaliBoCreate, in, 2, NULL, 0, out, &count, NULL, NULL);
	if (kr) {
		return to_errno(kr);
	}
	*handle = (uint32_t)out[0];
	*va = out[1];
	*backed = out[2];
	return 0;
}

static int
iokit_destroy(void *ctx, uint32_t handle)
{
	uint64_t in[1] = { handle };

	(void)ctx;
	return to_errno(IOConnectCallMethod(connection, kB2LMaliBoFree, in, 1, NULL, 0, NULL, NULL, NULL, NULL));
}

static int
iokit_import(void *ctx, uint32_t surface, uint32_t *handle, uint64_t *va, uint64_t *bytes)
{
	uint64_t in[1] = { surface }, out[4] = { 0, 0, 0, 0 };
	uint32_t count = 4;

	(void)ctx;
	kern_return_t kr = IOConnectCallMethod(connection, kB2LMaliBoImport, in, 1, NULL, 0, out, &count, NULL, NULL);
	if (kr) {
		return to_errno(kr);
	}
	*handle = (uint32_t)out[0];
	*va = out[1];
	*bytes = out[2];
	return 0;
}

static int
iokit_set_flags(void *ctx, uint32_t handle, uint32_t flags)
{
	uint64_t in[2] = { handle, flags };

	(void)ctx;
	return to_errno(IOConnectCallMethod(connection, kB2LMaliBoSetFlags, in, 2, NULL, 0, NULL, NULL, NULL, NULL));
}

static void *
iokit_map(void *ctx, uint32_t handle, uint64_t bytes)
{
	mach_vm_address_t address = 0;
	mach_vm_size_t size = 0;

	(void)ctx;
	if (IOConnectMapMemory64(connection, handle, mach_task_self(), &address, &size, kIOMapAnywhere) != KERN_SUCCESS) {
		return NULL;
	}
	if (size < bytes) {
		IOConnectUnmapMemory64(connection, handle, mach_task_self(), address);
		return NULL;
	}
	return (void *)(uintptr_t)address;
}

static void
iokit_unmap(void *ctx, uint32_t handle, void *address, uint64_t bytes)
{
	(void)ctx; (void)bytes;
	IOConnectUnmapMemory64(connection, handle, mach_task_self(), (mach_vm_address_t)(uintptr_t)address);
}

static int
iokit_submit(void *ctx, uint64_t job, uint32_t flags, const uint32_t *handles, uint32_t count,
    uint32_t *status, uint64_t *number)
{
	/* Most jobs name a few dozen buffers: no allocation for those. */
	struct {
		struct b2l_mali_bo_submit header;
		uint32_t handles[254];
	} small;
	struct b2l_mali_bo_submit *request = &small.header;
	size_t size = sizeof(*request) + (size_t)count * sizeof(uint32_t);
	uint64_t out[4] = { 0, 0, 0, 0 };
	uint32_t out_count = 4;

	(void)ctx;
	if (count > 254 && (request = malloc(size)) == NULL) {
		return ENOMEM;
	}
	request->job = job;
	request->flags = flags;
	request->handle_count = count;
	memcpy(request + 1, handles, (size_t)count * sizeof(uint32_t));
	kern_return_t kr = IOConnectCallMethod(connection, kB2LMaliBoSubmit, NULL, 0, request, size, out, &out_count,
	    NULL, NULL);
	if (request != &small.header) {
		free(request);
	}
	if (kr) {
		return to_errno(kr);
	}
	*status = (uint32_t)out[0];
	*number = out[1];
	return 0;
}

/* The GPU is not coherent with the CPU caches (COHERENCY_FEATURES is 0):
 * write the lines back and drop them, so the GPU reads what the CPU wrote
 * and the CPU later reads what the GPU wrote. */
static void
iokit_flush(void *ctx, void *address, uint64_t bytes)
{
	uintptr_t line = (uintptr_t)address & ~(uintptr_t)63, end = (uintptr_t)address + bytes;

	(void)ctx;
#if defined(__aarch64__)
	for (; line < end; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r"(line));
	}
	__asm__ volatile ("dsb sy");
#else
	(void)line; (void)end;
#endif
}

static void
iokit_log(void *ctx, const char *text)
{
	(void)ctx;
	IOConnectCallMethod(connection, kB2LMaliBoLog, NULL, 0, text, strlen(text), NULL, NULL, NULL, NULL);
}

/*
 * A line from before the GPU device is open (b2l_drm.c). The kernel handles
 * kB2LMaliBoLog before it opens the buffer-object client, so this reaches the
 * diag log without taking the GPU. Used by every b2l_drm_logf() until
 * b2l_drm_open() replaces it with the device's own log.
 */
int b2l_iokit_early_log(const char *text);

__attribute__((used)) int
b2l_iokit_early_log(const char *text)
{
	if (connection == MACH_PORT_NULL) {
		io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("B2LMali"));

		if (service == MACH_PORT_NULL) {
			return 0;
		}
		if (IOServiceOpen(service, mach_task_self(), B2L_MALI_CLIENT_BO, &connection) != KERN_SUCCESS) {
			connection = MACH_PORT_NULL;
		}
		IOObjectRelease(service);
		if (connection == MACH_PORT_NULL) {
			return 0;
		}
	}
	return IOConnectCallMethod(connection, kB2LMaliBoLog, NULL, 0, text, strlen(text), NULL, NULL, NULL, NULL)
	    == KERN_SUCCESS;
}

static void
iokit_close(void *ctx)
{
	(void)ctx;
	if (connection != MACH_PORT_NULL) {
		IOServiceClose(connection);
		connection = MACH_PORT_NULL;
	}
}

int
b2l_drm_open_iokit(void)
{
	static const struct b2l_drm_backend backend = {
		NULL, iokit_info, iokit_create, iokit_destroy, iokit_import, iokit_set_flags, iokit_map, iokit_unmap,
		iokit_submit, iokit_flush, iokit_log, iokit_close,
	};

	for (int attempt = 0; attempt < B2L_IOKIT_WAIT_SECONDS && connection == MACH_PORT_NULL; attempt++) {
		io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("B2LMali"));

		if (service != MACH_PORT_NULL) {
			kern_return_t kr = IOServiceOpen(service, mach_task_self(), B2L_MALI_CLIENT_BO, &connection);

			IOObjectRelease(service);
			if (kr != KERN_SUCCESS) {
				/* Found but refused (b2l_gles is not 1): waiting changes nothing. */
				connection = MACH_PORT_NULL;
				errno = to_errno(kr);
				return -1;
			}
		} else {
			sleep(1);
		}
	}
	if (connection == MACH_PORT_NULL) {
		errno = ENODEV;
		return -1;
	}
	int fd = b2l_drm_open(&backend);
	if (fd < 0) {
		int saved = errno;

		iokit_close(NULL);
		errno = saved;
	}
	return fd;
}
