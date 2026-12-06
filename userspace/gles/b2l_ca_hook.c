/* SPDX-License-Identifier: BSD-2-Clause
 * Pointing backboardd's window server at Core Animation's OpenGL ES renderer
 * (docs/gpu-compositor.md). Phone only.
 *
 * iOS 26's window server tries Metal and then calls
 * CA::WindowServer::Server::sw_renderer(), which builds the software context.
 * When this library is loaded (boot argument b2l_gles=1) its constructor wraps
 * three QuartzCore functions:
 *
 *   sw_renderer()      the first call that creates the renderer goes through
 *                      to the original, and then a CA::OGL::GLESContext, made
 *                      by QuartzCore's own gles_new_context() on the EAGL
 *                      layer's object, takes the software context's place;
 *   push_surface()     the GLES context does not list its display surfaces
 *                      where push_surface() insists on finding them, so an
 *                      unlisted surface is listed for the length of the call;
 *   swap_begin()       everything drawn is finished on the GPU before the
 *                      framebuffer driver is handed the surface.
 *
 * Every address, entry instruction and structure offset comes from
 * b2l_ca_profile.h, which scripts/gen-gles-tables.py reads out of the local
 * shared cache at build time (nothing of it is in this repository). At run
 * time the cache UUID and the entry instructions must match, or nothing is
 * patched. Anything that fails before the GLES context is in place leaves the
 * software context where it was.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <libkern/OSCacheControl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <uuid/uuid.h>

#include "b2l_drm.h"
#include "b2l_eagl.h"
#include "b2l_gl.h"
#include "b2l_ca_profile.h"

#if B2L_CA_PROFILE

extern bool _dyld_get_shared_cache_uuid(uuid_t uuid);

typedef unsigned long b2l_uinteger;      /* Objective-C's NSUInteger, without Foundation */

#define FIELD(object, offset, type)     (*(type *)((uint8_t *)(object) + (offset)))
#define XSTR(x)                         #x
#define STR(x)                          XSTR(x)

/*
 * A wrapped function's first four instructions in the form the prepared root
 * actually executes (the offline precompiler's, see docs/arm64e-precompile.md),
 * then on into the rest of it: the way to call the original. Both forms are
 * checked to be movable when the profile is generated.
 */
#define ORIGINAL(name, NAME) \
	uint64_t b2l_ca_resume_##name; \
	__asm__(".text\n.p2align 2\n.globl _b2l_ca_original_" #name "\n_b2l_ca_original_" #name ":\n" \
	    " .long " STR(B2L_CA_##NAME##_DEV_W0) "\n .long " STR(B2L_CA_##NAME##_DEV_W1) "\n" \
	    " .long " STR(B2L_CA_##NAME##_DEV_W2) "\n .long " STR(B2L_CA_##NAME##_DEV_W3) "\n" \
	    " adrp x16, _b2l_ca_resume_" #name "@PAGE\n ldr x16, [x16, _b2l_ca_resume_" #name "@PAGEOFF]\n br x16\n")

ORIGINAL(sw_renderer, SW_RENDERER);
ORIGINAL(push_surface, PUSH_SURFACE);
ORIGINAL(swap_begin, SWAP_BEGIN);
void *b2l_ca_original_sw_renderer(void *server);
void b2l_ca_original_push_surface(void *context, void *surface, uintptr_t a, uintptr_t b, uintptr_t c);
uintptr_t b2l_ca_original_swap_begin(void *framebuffer, void *argument);

static uint64_t slide;
static struct b2l_eagl *eagl;           /* the one context of this process */
static void *gles_context;              /* the CA::OGL::GLESContext on it, once in use */
static bool attempted;
static uint64_t unlisted_pushes;

/*
 * IOSurfaces, as the EAGL layer wants them described.
 */
static int
surface_describe(void *reference, struct b2l_eagl_surface *out)
{
	IOSurfaceRef surface = reference;
	const size_t planes = IOSurfaceGetPlaneCount(surface);
	uint32_t base = 0;
	CFTypeRef offset = IOSurfaceCopyValue(surface, CFSTR("IOSurfaceOffset"));

	if (offset != NULL) {
		if (CFGetTypeID(offset) == CFNumberGetTypeID()) {
			CFNumberGetValue(offset, kCFNumberSInt32Type, &base);
		}
		CFRelease(offset);
	}
	memset(out, 0, sizeof(*out));
	out->id = IOSurfaceGetID(surface);
	out->pixel_format = IOSurfaceGetPixelFormat(surface);
	if (planes > B2L_EAGL_MAX_PLANES) {
		return -1;
	}
	if (planes == 0) {
		out->plane_count = 1;
		out->plane[0].width = (uint32_t)IOSurfaceGetWidth(surface);
		out->plane[0].height = (uint32_t)IOSurfaceGetHeight(surface);
		out->plane[0].stride = (uint32_t)IOSurfaceGetBytesPerRow(surface);
		out->plane[0].bytes_per_element = (uint32_t)IOSurfaceGetBytesPerElement(surface);
		out->plane[0].offset = base;
		return 0;
	}
	out->plane_count = (uint32_t)planes;
	for (size_t i = 0; i < planes; i++) {
		out->plane[i].width = (uint32_t)IOSurfaceGetWidthOfPlane(surface, i);
		out->plane[i].height = (uint32_t)IOSurfaceGetHeightOfPlane(surface, i);
		out->plane[i].stride = (uint32_t)IOSurfaceGetBytesPerRowOfPlane(surface, i);
		out->plane[i].bytes_per_element = (uint32_t)IOSurfaceGetBytesPerElementOfPlane(surface, i);
		/* Planes are laid out from the start of the surface's memory. */
		out->plane[i].offset = base + (uint32_t)((uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface, i) -
		    (uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface, 0));
	}
	return 0;
}

static int
surface_lock(void *reference, void **base)
{
	IOSurfaceRef surface = reference;
	uint32_t offset = 0;
	CFTypeRef value;

	if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != 0) {
		return -1;
	}
	/* The layer adds each plane's offset from the start of the memory. */
	value = IOSurfaceCopyValue(surface, CFSTR("IOSurfaceOffset"));
	if (value != NULL) {
		if (CFGetTypeID(value) == CFNumberGetTypeID()) {
			CFNumberGetValue(value, kCFNumberSInt32Type, &offset);
		}
		CFRelease(value);
	}
	*base = (uint8_t *)(IOSurfaceGetPlaneCount(surface) ? IOSurfaceGetBaseAddressOfPlane(surface, 0) :
	    IOSurfaceGetBaseAddress(surface)) - offset;
	return 0;
}

static void
surface_unlock(void *reference)
{
	IOSurfaceUnlock(reference, kIOSurfaceLockReadOnly, NULL);
}

static const struct b2l_eagl_surface_ops surface_ops = { surface_describe, surface_lock, surface_unlock };

/*
 * The object Core Animation holds. It is made with the runtime's C
 * interface, so this library defines no Objective-C class of its own.
 */
static b2l_uinteger
method_api(id self, SEL command)
{
	(void)self; (void)command;
	return B2L_CA_GLES_API;
}

static void *
method_macro_context(id self, SEL command)
{
	(void)self; (void)command;
	return b2l_eagl_macro_context(eagl);
}

static BOOL
method_attach_image(id self, SEL command, b2l_uinteger target, IOSurfaceRef surface, BOOL inverted)
{
	(void)self; (void)command;
	return b2l_eagl_attach_image(eagl, (unsigned)target, surface, inverted) == 0;
}

/* -texImageIOSurface:target:internalFormat:width:height:format:type:plane:invert:,
 * the SDK's declaration (EAGLIOSurface.h) with the private invert argument. */
static BOOL
method_tex_image_surface(id self, SEL command, IOSurfaceRef surface, b2l_uinteger target, b2l_uinteger internal_format,
    uint32_t width, uint32_t height, b2l_uinteger format, b2l_uinteger type, uint32_t plane, BOOL invert)
{
	(void)self; (void)command;
	return b2l_eagl_tex_image_surface(eagl, surface, (unsigned)target, (unsigned)internal_format, width, height,
	    (unsigned)format, (unsigned)type, plane, invert) == 0;
}

/* Anything else Core Animation might send: answered with zero, and logged. */
static uintptr_t
method_unknown(id self, SEL command)
{
	static unsigned reports;

	(void)self;
	if (reports < 16) {
		reports++;
		b2l_drm_logf("hook: the context was sent -%s", sel_getName(command));
	}
	return 0;
}

static BOOL
method_resolve(id self, SEL command, SEL wanted)
{
	(void)command;
	return class_addMethod((Class)self, wanted, (IMP)method_unknown, "Q@:");
}

static id
make_object(void)
{
	Class class = objc_allocateClassPair(objc_getClass("NSObject"), "B2LGLESContext", 0);

	if (class == Nil) {
		return nil;
	}
	class_addMethod(class, sel_registerName("API"), (IMP)method_api, "Q@:");
	class_addMethod(class, sel_registerName("getMacroContextPrivate"), (IMP)method_macro_context, "^v@:");
	class_addMethod(class, sel_registerName("attachImage:toCoreSurface:invertedRender:"), (IMP)method_attach_image,
	    "B@:Q^vB");
	class_addMethod(class,
	    sel_registerName("texImageIOSurface:target:internalFormat:width:height:format:type:plane:invert:"),
	    (IMP)method_tex_image_surface, "B@:^vQQIIQQIB");
	class_addMethod(object_getClass((id)class), sel_registerName("resolveInstanceMethod:"), (IMP)method_resolve,
	    "B@::");
	objc_registerClassPair(class);
	return class_createInstance(class, 0);
}

/*
 * One more check than the layer's own: a real IOSurface as the render
 * target, read back through IOSurfaceLock as the framebuffer driver and
 * every other process would read it.
 */
static int
surface_selftest(void)
{
	const int size = 64, bytes = 4, stride = size * bytes;
	const void *keys[] = { kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfaceBytesPerRow,
		kIOSurfacePixelFormat };
	const int32_t numbers[] = { size, size, bytes, stride, 0x42475241 };
	CFNumberRef values[5];
	void **table = b2l_eagl_macro_context(eagl);
	uint32_t texture = 0, framebuffer = 0, pixel = 0;
	int failed = 0;
#define ENTRY(name, type)       ((type)table[1 + b2l_eagl_entry_index(name)])
	typedef void (*fn_gen)(void *, int, uint32_t *);
	typedef void (*fn_2u)(void *, uint32_t, uint32_t);
	typedef void (*fn_fb)(void *, uint32_t, uint32_t, uint32_t, uint32_t, int);
	typedef void (*fn_4i)(void *, int, int, int, int);
	typedef void (*fn_4f)(void *, float, float, float, float);
	typedef void (*fn_1u)(void *, uint32_t);
	typedef void (*fn_0)(void *);
	typedef void (*fn_del)(void *, int, const uint32_t *);

	for (unsigned i = 0; i < 5; i++) {
		values[i] = CFNumberCreate(NULL, kCFNumberSInt32Type, &numbers[i]);
	}
	CFDictionaryRef properties = CFDictionaryCreate(NULL, keys, (const void **)values, 5,
	    &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	IOSurfaceRef surface = IOSurfaceCreate(properties);
	CFRelease(properties);
	for (unsigned i = 0; i < 5; i++) {
		CFRelease(values[i]);
	}
	if (surface == NULL) {
		return 1;
	}
	ENTRY("gen_textures", fn_gen)(table[0], 1, &texture);
	ENTRY("bind_texture", fn_2u)(table[0], 0x0de1, texture);
	if (b2l_eagl_attach_image(eagl, 0x0de1, surface, 0) != 0) {
		failed = 2;
	} else {
		ENTRY("gen_framebuffers_EXT", fn_gen)(table[0], 1, &framebuffer);
		ENTRY("bind_framebuffer_EXT", fn_2u)(table[0], 0x8d40, framebuffer);
		ENTRY("framebuffer_texture2D_EXT", fn_fb)(table[0], 0x8d40, 0x8ce0, 0x0de1, texture, 0);
		ENTRY("viewport", fn_4i)(table[0], 0, 0, size, size);
		ENTRY("disable", fn_1u)(table[0], 0x0c11);
		/* Red 0.25, green 0.5, blue 0.75: in BGRA memory, 0xff4080bf. */
		ENTRY("clear_color", fn_4f)(table[0], 0.25f, 0.5f, 0.75f, 1.0f);
		ENTRY("clear", fn_1u)(table[0], 0x4000);
		ENTRY("finish", fn_0)(table[0]);
		ENTRY("bind_framebuffer_EXT", fn_2u)(table[0], 0x8d40, 0);
		if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == 0) {
			const uint8_t *base = IOSurfaceGetBaseAddress(surface);

			memcpy(&pixel, base + (size / 2) * stride + (size / 2) * bytes, 4);
			IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
		}
		const int b = pixel & 0xff, g = (pixel >> 8) & 0xff, r = (pixel >> 16) & 0xff, a = pixel >> 24;
		if (b < 0xbc || b > 0xc2 || g < 0x7d || g > 0x83 || r < 0x3d || r > 0x43 || a != 0xff) {
			failed = 3;
		}
		ENTRY("delete_framebuffers_EXT", fn_del)(table[0], 1, &framebuffer);
	}
	ENTRY("bind_texture", fn_2u)(table[0], 0x0de1, 0);
	ENTRY("delete_textures", fn_del)(table[0], 1, &texture);
	ENTRY("finish", fn_0)(table[0]);
	CFRelease(surface);
	b2l_drm_logf("hook: IOSurface self-test %s (step %d, pixel 0x%08x)", failed ? "FAILED" : "passed", failed, pixel);
	return failed;
#undef ENTRY
}

/* The GLES context for the window server, or NULL to stay on software. */
static void *
make_gles_context(void)
{
	struct { int32_t api; int32_t unused; void *context; } arguments;
	void *(*new_context)(void *, void *, unsigned) = (void *(*)(void *, void *, unsigned))(B2L_CA_GLES_NEW_CONTEXT + slide);
	const struct b2l_mali_bo_info *info;
	int error = b2l_gl_init();

	if (error != 0) {
		b2l_drm_logf("hook: no GPU device (%d); staying on the software renderer", error);
		return NULL;
	}
	info = b2l_drm_info(b2l_gl_device());
	eagl = b2l_eagl_create(info != NULL ? info->options : 0, &surface_ops);
	if (eagl == NULL) {
		b2l_drm_logf("hook: no GL context; staying on the software renderer");
		return NULL;
	}
	if (!(info != NULL && (info->options & B2L_EAGL_OPTION_NO_SELFTEST)) &&
	    (b2l_eagl_selftest(eagl) != 0 || surface_selftest() != 0)) {
		b2l_drm_logf("hook: self-test failed; staying on the software renderer");
		return NULL;
	}
	if (info != NULL && (info->options & B2L_EAGL_OPTION_GIVE_UP)) {
		b2l_drm_logf("hook: asked to give up (b2l_gles_flags bit 8); staying on the software renderer");
		return NULL;
	}
	arguments.api = B2L_CA_GLES_API;
	arguments.unused = 0;
	arguments.context = make_object();
	if (arguments.context == NULL) {
		return NULL;
	}
	return new_context(&arguments, NULL, 0);
}

static void *
sw_renderer_hook(void *server)
{
	static bool reported;
	const bool creating = FIELD(server, B2L_CA_SERVER_RENDERER, void *) == NULL;
	void *renderer = b2l_ca_original_sw_renderer(server);

	if (!reported) {
		reported = true;
		b2l_drm_logf("hook: sw_renderer called for server %p, creating=%d renderer=%p", server, creating, renderer);
	}

	if (!creating || attempted) {
		return renderer;
	}
	attempted = true;
	void *software = FIELD(server, B2L_CA_SERVER_CONTEXT, void *);
	if (renderer == NULL || software == NULL || FIELD(renderer, 0, void *) != software) {
		b2l_drm_logf("hook: the renderer is not as expected; staying on the software renderer");
		return renderer;
	}
	void *gles = make_gles_context();
	if (gles == NULL) {
		return renderer;
	}
	/* The software context is left alive and unused: nothing has drawn
	 * with it, and tearing it down is not worth a guess at how. */
	FIELD(server, B2L_CA_SERVER_CONTEXT, void *) = gles;
	FIELD(renderer, 0, void *) = gles;
	gles_context = gles;
	b2l_drm_logf("hook: window server renderer is CA::OGL::GLESContext %p (software context %p set aside)", gles,
	    software);
	/* Once more, so the server's settings land on the new context. It takes
	 * the update path (the renderer field is set), which writes only base
	 * Context fields; if anything puts the software context back, the swap
	 * is undone and the server stays on software. */
	void *again = b2l_ca_original_sw_renderer(server);
	if (FIELD(server, B2L_CA_SERVER_CONTEXT, void *) != gles || FIELD(renderer, 0, void *) != gles) {
		b2l_drm_logf("hook: the software context came back (server %p, renderer %p); staying on software",
		    FIELD(server, B2L_CA_SERVER_CONTEXT, void *), FIELD(renderer, 0, void *));
		gles_context = NULL;
		return again;
	}
	return again;
}

static bool
listed(void *head, void *surface)
{
	for (void *at = head; at != NULL; at = FIELD(at, B2L_CA_SURFACE_NEXT, void *)) {
		if (at == surface) {
			return true;
		}
	}
	return false;
}

static void
push_surface_hook(void *context, void *surface, uintptr_t a, uintptr_t b, uintptr_t c)
{
	void (*track)(void *, void *) = (void (*)(void *, void *))(B2L_CA_TRACK_SURFACE + slide);

	if (context != gles_context || gles_context == NULL || surface == NULL ||
	    listed(FIELD(context, B2L_CA_CONTEXT_SURFACES, void *), surface) ||
	    listed(FIELD(context, B2L_CA_CONTEXT_TRANSIENT_SURFACES, void *), surface)) {
		b2l_ca_original_push_surface(context, surface, a, b, c);
		return;
	}
	/* On neither list: whatever its link says is stale. */
	FIELD(surface, B2L_CA_SURFACE_NEXT, void *) = NULL;
	track(context, surface);
	b2l_ca_original_push_surface(context, surface, a, b, c);
	void **head = &FIELD(context, (FIELD(surface, B2L_CA_SURFACE_FLAGS, uint32_t) & B2L_CA_SURFACE_TRANSIENT) ?
	    B2L_CA_CONTEXT_TRANSIENT_SURFACES : B2L_CA_CONTEXT_SURFACES, void *);
	for (void **link = head; *link != NULL; link = &FIELD(*link, B2L_CA_SURFACE_NEXT, void *)) {
		if (*link == surface) {
			*link = FIELD(surface, B2L_CA_SURFACE_NEXT, void *);
			FIELD(surface, B2L_CA_SURFACE_NEXT, void *) = NULL;
			break;
		}
	}
	if (unlisted_pushes++ == 0) {
		b2l_drm_logf("hook: first unlisted surface %p pushed", surface);
	}
}

static uintptr_t
swap_begin_hook(void *framebuffer, void *argument)
{
	static bool reported;

	if (!reported) {
		reported = true;
		b2l_drm_logf("hook: swap_begin called, GLES context %s", gles_context != NULL ? "in use" : "not in use");
	}
	if (gles_context != NULL) {
		b2l_eagl_finish(eagl);
	}
	return b2l_ca_original_swap_begin(framebuffer, argument);
}

static bool
patch(uint64_t address, const uint32_t *words, const uint32_t *device_words, void *hook, uint64_t *resume)
{
	uint32_t *target = (uint32_t *)(address + slide);
	vm_address_t page = (vm_address_t)target & ~(vm_address_t)(vm_page_size - 1);
	/* ldr x16, #8; br x16; .quad hook */
	const struct { uint32_t ldr, br; uint64_t address; } jump = { 0x58000050, 0xd61f0200, (uint64_t)hook };
	const vm_size_t length = ((vm_address_t)target + sizeof(jump) - page + vm_page_size - 1) &
	    ~(vm_size_t)(vm_page_size - 1);

	if (memcmp(target, words, 16) != 0 && memcmp(target, device_words, 16) != 0) {
		return false;
	}
	*resume = (uint64_t)(target + 4);
	if (vm_protect(mach_task_self(), page, length, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		return false;
	}
	memcpy(target, &jump, sizeof(jump));
	sys_icache_invalidate(target, sizeof(jump));
	return vm_protect(mach_task_self(), page, length, FALSE, VM_PROT_READ | VM_PROT_EXECUTE) == KERN_SUCCESS;
}

__attribute__((constructor)) static void
b2l_gles_start(void)
{
	static const uint8_t expected[16] = B2L_CA_CACHE_UUID;
	static const uint32_t sw_renderer_words[4] = { B2L_CA_SW_RENDERER_W0, B2L_CA_SW_RENDERER_W1,
		B2L_CA_SW_RENDERER_W2, B2L_CA_SW_RENDERER_W3 };
	static const uint32_t sw_renderer_device_words[4] = { B2L_CA_SW_RENDERER_DEV_W0,
		B2L_CA_SW_RENDERER_DEV_W1, B2L_CA_SW_RENDERER_DEV_W2, B2L_CA_SW_RENDERER_DEV_W3 };
	static const uint32_t push_surface_words[4] = { B2L_CA_PUSH_SURFACE_W0, B2L_CA_PUSH_SURFACE_W1,
		B2L_CA_PUSH_SURFACE_W2, B2L_CA_PUSH_SURFACE_W3 };
	static const uint32_t push_surface_device_words[4] = { B2L_CA_PUSH_SURFACE_DEV_W0,
		B2L_CA_PUSH_SURFACE_DEV_W1, B2L_CA_PUSH_SURFACE_DEV_W2, B2L_CA_PUSH_SURFACE_DEV_W3 };
	static const uint32_t swap_begin_words[4] = { B2L_CA_SWAP_BEGIN_W0, B2L_CA_SWAP_BEGIN_W1,
		B2L_CA_SWAP_BEGIN_W2, B2L_CA_SWAP_BEGIN_W3 };
	static const uint32_t swap_begin_device_words[4] = { B2L_CA_SWAP_BEGIN_DEV_W0,
		B2L_CA_SWAP_BEGIN_DEV_W1, B2L_CA_SWAP_BEGIN_DEV_W2, B2L_CA_SWAP_BEGIN_DEV_W3 };
	const struct {
		const char *name;
		uint64_t address;
		const uint32_t *cache;
		const uint32_t *device;
	} entries[] = {
		{ "sw_renderer", B2L_CA_SW_RENDERER, sw_renderer_words, sw_renderer_device_words },
		{ "push_surface", B2L_CA_PUSH_SURFACE, push_surface_words, push_surface_device_words },
		{ "swap_begin", B2L_CA_SWAP_BEGIN, swap_begin_words, swap_begin_device_words },
	};
	uuid_t uuid;
	bool found = false;

	b2l_drm_logf("hook: library constructor running in pid %d", getpid());
	if (!_dyld_get_shared_cache_uuid(uuid) || memcmp(uuid, expected, 16) != 0) {
		b2l_drm_logf("hook: not the shared cache this library was built for; nothing patched");
		return;
	}
	for (uint32_t i = 0; i < _dyld_image_count() && !found; i++) {
		const char *name = _dyld_get_image_name(i);
		const char *tail = name != NULL ? strstr(name, "/QuartzCore.framework/QuartzCore") : NULL;

		if (tail != NULL && tail[strlen("/QuartzCore.framework/QuartzCore")] == 0) {
			slide = (uint64_t)_dyld_get_image_header(i) - B2L_CA_QUARTZCORE;
			found = true;
		}
	}
	if (!found) {
		b2l_drm_logf("hook: QuartzCore is not loaded; nothing patched");
		return;
	}
	/* All three or none: check every entry before changing the first. The
	 * cache's own words and the prepared root's precompiled form are both
	 * accepted; the hook replays the precompiled form. */
	for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); i++) {
		const uint32_t *live = (const uint32_t *)(entries[i].address + slide);

		if (memcmp(live, entries[i].cache, 16) != 0 && memcmp(live, entries[i].device, 16) != 0) {
			b2l_drm_logf("hook: %s entry instructions differ (live %08x, cache %08x, device %08x);"
			    " nothing patched", entries[i].name, live[0], entries[i].cache[0], entries[i].device[0]);
			return;
		}
	}
	if (!patch(B2L_CA_PUSH_SURFACE, push_surface_words, push_surface_device_words, push_surface_hook,
	        &b2l_ca_resume_push_surface) ||
	    !patch(B2L_CA_SWAP_BEGIN, swap_begin_words, swap_begin_device_words, swap_begin_hook,
	        &b2l_ca_resume_swap_begin) ||
	    !patch(B2L_CA_SW_RENDERER, sw_renderer_words, sw_renderer_device_words, sw_renderer_hook,
	        &b2l_ca_resume_sw_renderer)) {
		/* The two patched first only pass through while there is no GLES
		 * context, so a failure part way leaves the window server as it was. */
		b2l_drm_logf("hook: could not patch QuartzCore");
		return;
	}
	b2l_drm_logf("hook: installed, QuartzCore slide 0x%llx", (unsigned long long)slide);
}

#else /* !B2L_CA_PROFILE */

__attribute__((constructor)) static void
b2l_gles_start(void)
{
	b2l_drm_logf("hook: built without a QuartzCore profile; the window server is not changed");
}

#endif
