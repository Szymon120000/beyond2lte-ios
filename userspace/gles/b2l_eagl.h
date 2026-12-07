/* SPDX-License-Identifier: BSD-2-Clause
 * The EAGL layer's C interface (b2l_eagl.c): what the Objective-C object
 * Core Animation holds is built from on the phone (b2l_ca_hook.c), and what
 * host tests drive directly. See docs/gpu-compositor.md.
 */
#ifndef B2L_EAGL_H
#define B2L_EAGL_H

#include <stdint.h>
#include "b2l_gl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* b2l_gles_flags, as the kernel passes them on. */
#define B2L_EAGL_OPTION_NO_SELFTEST     (1u << 0)
#define B2L_EAGL_OPTION_NO_IMPORT       (1u << 1)       /* upload sampled surfaces instead of using them in place; render targets still import */
#define B2L_EAGL_OPTION_CHECK_ERRORS    (1u << 2)       /* ask for the GL error after every entry, and log it */
#define B2L_EAGL_OPTION_LOG_SHADERS     (1u << 3)       /* log the first shader sources even when they compile */
#define B2L_EAGL_OPTION_NO_FETCH        (1u << 4)       /* do not offer GL_EXT_shader_framebuffer_fetch */
/* Bits 5 to 7 are the driver's: B2L_GL_OPTION_* in b2l_gl.h. */
#define B2L_EAGL_OPTION_GIVE_UP         (1u << 8)       /* open everything, then stay on software: tests the way back */
#define B2L_EAGL_OPTION_PROBE           (1u << 9)       /* read a few pixels of the finished frame back, as a check */

#define B2L_EAGL_MAX_PLANES             4

/* A surface as the layer needs to know it: an IOSurface on the phone. */
struct b2l_eagl_surface {
	uint32_t id;
	uint32_t pixel_format;          /* four-character code */
	uint32_t plane_count;           /* at least 1 */
	struct {
		uint32_t width, height;
		uint32_t stride;        /* bytes per row */
		uint32_t offset;        /* from the start of the surface's memory */
		uint32_t bytes_per_element;
	} plane[B2L_EAGL_MAX_PLANES];
};

struct b2l_eagl_surface_ops {
	int (*describe)(void *surface, struct b2l_eagl_surface *out);
	/* For uploads: the address of the surface's memory, held readable
	 * until unlock. */
	int (*lock)(void *surface, void **base);
	void (*unlock)(void *surface);
};

struct b2l_eagl_stats {
	uint64_t calls, draws, flushes, stub_calls, gl_errors;
	uint64_t shaders, shaders_failed, shaders_repaired;
	uint64_t surfaces_attached, surfaces_uploaded, surfaces_refused;
	uint32_t surface_textures;
};

struct b2l_eagl;

B2L_EXPORT struct b2l_eagl *b2l_eagl_create(uint32_t options, const struct b2l_eagl_surface_ops *ops);
B2L_EXPORT void b2l_eagl_destroy(struct b2l_eagl *eagl);

/* What -getMacroContextPrivate answers: a pointer to { first argument of
 * every call, function pointers... }. */
B2L_EXPORT void *b2l_eagl_macro_context(struct b2l_eagl *eagl);
B2L_EXPORT unsigned b2l_eagl_entry_count(void);
B2L_EXPORT int b2l_eagl_entry_index(const char *name);        /* -1: no such entry */
B2L_EXPORT int b2l_eagl_entry_implemented(unsigned index);

/* -attachImage:toCoreSurface:invertedRender: and
 * -texImageIOSurface:target:internalFormat:width:height:format:type:plane:invert:
 * for the texture bound to `target`. 0, or an errno value. */
B2L_EXPORT int b2l_eagl_attach_image(struct b2l_eagl *eagl, unsigned target, void *surface, int inverted);
B2L_EXPORT int b2l_eagl_tex_image_surface(struct b2l_eagl *eagl, void *surface, unsigned target,
    unsigned internal_format, unsigned width, unsigned height, unsigned format, unsigned type, unsigned plane,
    int invert);

/* Everything drawn has finished on the GPU. */
B2L_EXPORT void b2l_eagl_finish(struct b2l_eagl *eagl);
B2L_EXPORT void b2l_eagl_get_stats(struct b2l_eagl *eagl, struct b2l_eagl_stats *stats);

/* Draw a few things off screen and read them back (b2l_eagl_selftest.c).
 * 0 when every check passed; otherwise the number of the first that failed. */
B2L_EXPORT int b2l_eagl_selftest(struct b2l_eagl *eagl);

/* Used by the generated stubs. */
uintptr_t b2l_eagl_unimplemented(struct b2l_eagl *eagl, unsigned index, const char *name);

#ifdef __cplusplus
}
#endif

#endif /* B2L_EAGL_H */
