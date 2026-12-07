/* SPDX-License-Identifier: BSD-2-Clause
 * What Core Animation's OpenGL ES renderer expects of an EAGLContext, on Mesa
 * (docs/gpu-compositor.md).
 *
 * CA::OGL::GLESContext never calls gl*() functions. It asks its EAGLContext
 * for a "macro context": a structure whose first word it hands back as the
 * first argument of every call, followed by a table of function pointers in
 * the order of Apple's gliDispatch.h. It also sends the context two
 * messages that give a texture an IOSurface as its storage.
 *
 * This file is that context. The table is built from b2l_gli_table.h, which
 * scripts/gen-gles-tables.py generates at build time from the gliDispatch.h
 * of the macOS SDK on the build machine: entry order, the SDK's own prototype
 * for every function below named b2l_gli_<entry> (so a wrong argument list
 * does not compile), and a logging stub for every other entry. Nothing from
 * that header is in this repository.
 *
 * Each entry makes the Mesa context current on the calling thread and calls
 * the same GL function, after smoothing over the places where Apple's GLES
 * and Mesa's differ: ARB shader-object names, BGRA uploads, Apple-only
 * parameters. Entries are serialized by one lock.
 */
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "util/glheader.h"
#include "util/format/u_formats.h"
#include "glapi/glapi.h"
#include "main/dispatch.h"

#include "b2l_gl.h"
#include "b2l_drm.h"
#include "b2l_eagl.h"

/* The one name in the SDK's prototypes that Mesa's GL headers lack. The ARB
 * handle type is theirs: pointer-sized on Apple platforms, as the SDK's. */
typedef struct b2l_eagl *GLIContext;
#include "b2l_gli_table.h"

#ifndef GL_BGRA_EXT
#define GL_BGRA_EXT 0x80E1
#endif
#define B2L_GL_TEXTURE_BINDING_2D       0x8069
#define B2L_GL_UNPACK_ROW_LENGTH        0x0CF2
#define B2L_EAGL_SUMMARY_NS             5000000000ull
#define B2L_EAGL_LOG_CHUNK              180
#define B2L_EAGL_MAX_SHADERS            64      /* being built at one time */
#define B2L_EAGL_REPORTS                24      /* of any one kind */

struct b2l_eagl_import {
	GLuint texture;
	uint32_t surface;
	uint32_t width, height;
	uint32_t stride, offset;
	void *reference;                /* borrowed; alive while the texture is */
	bool render_target;
};

struct b2l_eagl_shader {
	GLuint name;
	GLenum type;
	char *source;
};

struct b2l_eagl {
	struct b2l_gl_context *gl;
	pthread_mutex_t lock;
	uint32_t options;
	struct b2l_eagl_surface_ops surface_ops;
	char *extensions;
	/* Textures whose storage is a surface, so one that becomes a render
	 * target can be marked for the kernel. */
	struct b2l_eagl_import *imports;
	unsigned import_count, import_capacity;
	struct b2l_eagl_shader shaders[B2L_EAGL_MAX_SHADERS];
	struct b2l_eagl_stats stats;
	uint64_t summary_ns;
	unsigned stub_reports, error_reports, shader_reports, surface_reports;
	/* What one frame is made of: the first few are logged, then one in
	 * sixty. A frame that clears the whole surface and draws almost
	 * nothing is not the same defect as one that draws everything into a
	 * surface that never reaches the panel. */
	uint64_t frames;
	uint64_t frame_draws, frame_vertices, frame_clears, frame_full_clears;
	uint64_t frame_textures, frame_scissors, tex2d_calls;
	/* Draws whose texture is a surface: what a frame samples, not just what
	 * it draws. A window that is one quad over a black surface looks
	 * exactly like a window that was never drawn at all. */
	GLuint cur_texture;
	uint64_t frame_sampled_draws;
	uint32_t frame_sampled_surfaces[4];
	unsigned frame_sampled_count;
	uint64_t content_checks, upload_checks;
	/* Where the frame's draws went: fbo, the surface behind it, and how many
	 * draws each got. A frame is usually spread over two display buffers. */
	struct {
		GLuint fbo;
		uint32_t surface;
		uint64_t draws;
	} frame_targets[4];
	unsigned frame_target_count;
	GLuint draw_fbo;
	GLint viewport[4];
	bool scissor_on;
	GLint scissor_box[4];
	/* Which texture each framebuffer draws into: what that texture's
	 * storage is becomes known only where the surface is attached. */
	struct {
		GLuint fbo, texture;
	} targets[8];
	unsigned probes, tex_reports, target_reports, clear_reports;
	/* What Core Animation holds: [0] comes back as the first argument. */
	void *macro[1 + B2L_GLI_TOTAL];
};

static uint64_t
now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Long text (shader sources, compiler logs) in pieces the kernel log takes. */
static void
log_text(const char *label, const char *text)
{
	size_t length = strlen(text);

	for (size_t at = 0; at < length;) {
		size_t n = length - at;
		const char *newline;

		if (n > B2L_EAGL_LOG_CHUNK) {
			n = B2L_EAGL_LOG_CHUNK;
		}
		newline = memchr(text + at, '\n', n);
		if (newline != NULL) {
			n = (size_t)(newline - (text + at));
		}
		if (n > 0) {
			b2l_drm_logf("eagl: %s| %.*s", label, (int)n, text + at);
		}
		at += n + (newline != NULL);
	}
}

static void
summary(struct b2l_eagl *e)
{
	uint64_t now = now_ns();
	struct b2l_drm_stats drm;

	if (now - e->summary_ns < B2L_EAGL_SUMMARY_NS) {
		return;
	}
	e->summary_ns = now;
	b2l_drm_get_stats(b2l_gl_device(), &drm);
	b2l_drm_logf("eagl: %llu calls, %llu draws, %llu flushes, %u surface textures (%llu attached, %llu uploaded, %llu refused), "
	    "%llu shaders (%llu failed, %llu repaired), %llu GL errors, %llu stub calls; drm %llu jobs %llu failed, %u buffers %llu MiB",
	    (unsigned long long)e->stats.calls, (unsigned long long)e->stats.draws, (unsigned long long)e->stats.flushes,
	    e->import_count, (unsigned long long)e->stats.surfaces_attached, (unsigned long long)e->stats.surfaces_uploaded,
	    (unsigned long long)e->stats.surfaces_refused, (unsigned long long)e->stats.shaders,
	    (unsigned long long)e->stats.shaders_failed, (unsigned long long)e->stats.shaders_repaired,
	    (unsigned long long)e->stats.gl_errors, (unsigned long long)e->stats.stub_calls,
	    (unsigned long long)drm.submits, (unsigned long long)drm.failed, drm.buffers,
	    (unsigned long long)(drm.buffer_bytes >> 20));
}

/* Every entry starts here: the lock, and the context current on this thread. */
static struct _glapi_table *
enter(struct b2l_eagl *e)
{
	pthread_mutex_lock(&e->lock);
	e->stats.calls++;
	return b2l_gl_make_current(e->gl);
}

static void
leave(struct b2l_eagl *e, struct _glapi_table *d, const char *entry)
{
	if (e->options & B2L_EAGL_OPTION_CHECK_ERRORS) {
		GLenum error = CALL_GetError(d, ());

		if (error != GL_NO_ERROR) {
			e->stats.gl_errors++;
			if (e->error_reports < B2L_EAGL_REPORTS) {
				e->error_reports++;
				b2l_drm_logf("eagl: %s left GL error 0x%x", entry, error);
			}
		}
	}
	if ((e->stats.calls & 1023) == 0) {
		summary(e);
	}
	pthread_mutex_unlock(&e->lock);
}

#define ENTER(e)        struct _glapi_table *d = enter(e)
#define LEAVE(e)        leave(e, d, __func__ + 8)       /* past "b2l_gli_" */

/* An entry this file has no function for was called. Core Animation is not
 * known to use any of them; the first few are logged so one that it does use
 * shows up. They return zero in every register a result could be read from. */
uintptr_t
b2l_eagl_unimplemented(struct b2l_eagl *e, unsigned index, const char *name)
{
	pthread_mutex_lock(&e->lock);
	e->stats.stub_calls++;
	if (e->stub_reports < B2L_EAGL_REPORTS) {
		e->stub_reports++;
		b2l_drm_logf("eagl: entry %u (%s) is not implemented", index, name);
	}
	pthread_mutex_unlock(&e->lock);
	return 0;
}

/*
 * State and queries.
 */
const GLubyte *
b2l_gli_get_string(GLIContext e, GLenum name)
{
	const GLubyte *result;

	ENTER(e);
	if (name == GL_EXTENSIONS) {
		result = (const GLubyte *)e->extensions;
	} else if (name == GL_VENDOR || name == GL_RENDERER || name == GL_VERSION ||
	    name == GL_SHADING_LANGUAGE_VERSION) {
		result = CALL_GetString(d, (name));
	} else {
		/* Apple-only names. Callers compare the result as a string. */
		result = (const GLubyte *)"";
	}
	LEAVE(e);
	return result != NULL ? result : (const GLubyte *)"";
}

void
b2l_gli_get_integerv(GLIContext e, GLenum pname, GLint *params)
{
	ENTER(e);
	CALL_GetIntegerv(d, (pname, params));
	LEAVE(e);
}

void
b2l_gli_get_floatv(GLIContext e, GLenum pname, GLfloat *params)
{
	ENTER(e);
	CALL_GetFloatv(d, (pname, params));
	LEAVE(e);
}

void
b2l_gli_get_booleanv(GLIContext e, GLenum pname, GLboolean *params)
{
	ENTER(e);
	CALL_GetBooleanv(d, (pname, params));
	LEAVE(e);
}

GLenum
b2l_gli_get_error(GLIContext e)
{
	GLenum error;

	pthread_mutex_lock(&e->lock);
	e->stats.calls++;
	error = CALL_GetError(b2l_gl_make_current(e->gl), ());
	if (error != GL_NO_ERROR) {
		e->stats.gl_errors++;
	}
	pthread_mutex_unlock(&e->lock);
	return error;
}

GLboolean
b2l_gli_is_enabled(GLIContext e, GLenum cap)
{
	GLboolean result;

	ENTER(e);
	result = CALL_IsEnabled(d, (cap));
	LEAVE(e);
	return result;
}

GLboolean
b2l_gli_is_texture(GLIContext e, GLuint texture)
{
	GLboolean result;

	ENTER(e);
	result = CALL_IsTexture(d, (texture));
	LEAVE(e);
	return result;
}

void
b2l_gli_enable(GLIContext e, GLenum cap)
{
	ENTER(e);
	if (cap == GL_SCISSOR_TEST) {
		e->scissor_on = true;
	}
	CALL_Enable(d, (cap));
	LEAVE(e);
}

void
b2l_gli_disable(GLIContext e, GLenum cap)
{
	ENTER(e);
	if (cap == GL_SCISSOR_TEST) {
		e->scissor_on = false;
	}
	CALL_Disable(d, (cap));
	LEAVE(e);
}

void
b2l_gli_hint(GLIContext e, GLenum target, GLenum mode)
{
	ENTER(e);
	CALL_Hint(d, (target, mode));
	LEAVE(e);
}

void
b2l_gli_viewport(GLIContext e, GLint x, GLint y, GLsizei width, GLsizei height)
{
	ENTER(e);
	e->viewport[0] = x;
	e->viewport[1] = y;
	e->viewport[2] = width;
	e->viewport[3] = height;
	CALL_Viewport(d, (x, y, width, height));
	LEAVE(e);
}

void
b2l_gli_scissor(GLIContext e, GLint x, GLint y, GLsizei width, GLsizei height)
{
	ENTER(e);
	e->scissor_box[0] = x;
	e->scissor_box[1] = y;
	e->scissor_box[2] = width;
	e->scissor_box[3] = height;
	e->frame_scissors++;
	CALL_Scissor(d, (x, y, width, height));
	LEAVE(e);
}

/* Whether the scissor box, if enabled, covers everything the viewport does.
 * A clear with the test off or with such a box is a clear of the whole frame. */
static bool
clears_everything(struct b2l_eagl *e)
{
	if (!e->scissor_on) {
		return true;
	}
	return e->scissor_box[0] <= e->viewport[0] && e->scissor_box[1] <= e->viewport[1] &&
	    e->scissor_box[2] >= e->viewport[2] && e->scissor_box[3] >= e->viewport[3];
}

void
b2l_gli_clear(GLIContext e, GLbitfield mask)
{
	ENTER(e);
	if ((mask & GL_COLOR_BUFFER_BIT) != 0) {
		bool full = clears_everything(e);

		e->frame_clears++;
		if (full) {
			e->frame_full_clears++;
		}
		if (e->clear_reports < 4) {
			e->clear_reports++;
			b2l_drm_logf("eagl: clear mask 0x%x %s scissor %d,%d %dx%d viewport %d,%d %dx%d",
			    (unsigned)mask, full ? "whole" : "inside",
			    e->scissor_box[0], e->scissor_box[1], e->scissor_box[2], e->scissor_box[3],
			    e->viewport[0], e->viewport[1], e->viewport[2], e->viewport[3]);
		}
	}
	CALL_Clear(d, (mask));
	LEAVE(e);
}

void
b2l_gli_clear_color(GLIContext e, GLclampf red, GLclampf green, GLclampf blue, GLclampf alpha)
{
	ENTER(e);
	CALL_ClearColor(d, (red, green, blue, alpha));
	LEAVE(e);
}

void
b2l_gli_clear_stencil(GLIContext e, GLint s)
{
	ENTER(e);
	CALL_ClearStencil(d, (s));
	LEAVE(e);
}

void
b2l_gli_clear_depthf(GLIContext e, GLclampf depth)
{
	ENTER(e);
	CALL_ClearDepthf(d, (depth));
	LEAVE(e);
}

void
b2l_gli_color_mask(GLIContext e, GLboolean red, GLboolean green, GLboolean blue, GLboolean alpha)
{
	ENTER(e);
	CALL_ColorMask(d, (red, green, blue, alpha));
	LEAVE(e);
}

void
b2l_gli_depth_mask(GLIContext e, GLboolean flag)
{
	ENTER(e);
	CALL_DepthMask(d, (flag));
	LEAVE(e);
}

void
b2l_gli_depth_func(GLIContext e, GLenum func)
{
	ENTER(e);
	CALL_DepthFunc(d, (func));
	LEAVE(e);
}

void
b2l_gli_stencil_func(GLIContext e, GLenum func, GLint ref, GLuint mask)
{
	ENTER(e);
	CALL_StencilFunc(d, (func, ref, mask));
	LEAVE(e);
}

void
b2l_gli_stencil_op(GLIContext e, GLenum fail, GLenum zfail, GLenum zpass)
{
	ENTER(e);
	CALL_StencilOp(d, (fail, zfail, zpass));
	LEAVE(e);
}

void
b2l_gli_stencil_mask(GLIContext e, GLuint mask)
{
	ENTER(e);
	CALL_StencilMask(d, (mask));
	LEAVE(e);
}

void
b2l_gli_cull_face(GLIContext e, GLenum mode)
{
	ENTER(e);
	CALL_CullFace(d, (mode));
	LEAVE(e);
}

void
b2l_gli_front_face(GLIContext e, GLenum mode)
{
	ENTER(e);
	CALL_FrontFace(d, (mode));
	LEAVE(e);
}

void
b2l_gli_line_width(GLIContext e, GLfloat width)
{
	ENTER(e);
	CALL_LineWidth(d, (width));
	LEAVE(e);
}

void
b2l_gli_polygon_offset(GLIContext e, GLfloat factor, GLfloat units)
{
	ENTER(e);
	CALL_PolygonOffset(d, (factor, units));
	LEAVE(e);
}

void
b2l_gli_sample_coverage(GLIContext e, GLclampf value, GLboolean invert)
{
	ENTER(e);
	CALL_SampleCoverage(d, (value, invert));
	LEAVE(e);
}

void
b2l_gli_blend_func(GLIContext e, GLenum sfactor, GLenum dfactor)
{
	ENTER(e);
	CALL_BlendFunc(d, (sfactor, dfactor));
	LEAVE(e);
}

void
b2l_gli_blend_func_separate(GLIContext e, GLenum sfactorRGB, GLenum dfactorRGB, GLenum sfactorAlpha,
    GLenum dfactorAlpha)
{
	ENTER(e);
	CALL_BlendFuncSeparate(d, (sfactorRGB, dfactorRGB, sfactorAlpha, dfactorAlpha));
	LEAVE(e);
}

void
b2l_gli_blend_equation(GLIContext e, GLenum mode)
{
	ENTER(e);
	CALL_BlendEquation(d, (mode));
	LEAVE(e);
}

void
b2l_gli_blend_equation_separate_EXT(GLIContext e, GLenum equationRGB, GLenum equationAlpha)
{
	ENTER(e);
	CALL_BlendEquationSeparate(d, (equationRGB, equationAlpha));
	LEAVE(e);
}

void
b2l_gli_blend_color(GLIContext e, GLclampf red, GLclampf green, GLclampf blue, GLclampf alpha)
{
	ENTER(e);
	CALL_BlendColor(d, (red, green, blue, alpha));
	LEAVE(e);
}

/* Unpack and pack state. Apple's client-storage and row-bytes parameters
 * have no meaning here and are dropped. */
void
b2l_gli_pixel_storei(GLIContext e, GLenum pname, GLint param)
{
	ENTER(e);
	switch (pname) {
	case GL_UNPACK_ALIGNMENT:
	case GL_PACK_ALIGNMENT:
	case GL_UNPACK_ROW_LENGTH:
	case GL_UNPACK_SKIP_ROWS:
	case GL_UNPACK_SKIP_PIXELS:
	case GL_PACK_ROW_LENGTH:
	case GL_PACK_SKIP_ROWS:
	case GL_PACK_SKIP_PIXELS:
		CALL_PixelStorei(d, (pname, param));
		break;
	default:
		break;
	}
	LEAVE(e);
}

/*
 * Textures.
 */
static void
forget_import(struct b2l_eagl *e, GLuint texture)
{
	for (unsigned i = 0; i < e->import_count; i++) {
		if (e->imports[i].texture == texture) {
			e->imports[i] = e->imports[--e->import_count];
			return;
		}
	}
}

static void
remember_import(struct b2l_eagl *e, GLuint texture, uint32_t surface, uint32_t width, uint32_t height,
    uint32_t stride, uint32_t offset, void *reference, bool render_target)
{
	forget_import(e, texture);
	if (e->import_count == e->import_capacity) {
		unsigned capacity = e->import_capacity ? e->import_capacity * 2 : 64;
		struct b2l_eagl_import *grown = realloc(e->imports, capacity * sizeof(*grown));

		if (grown == NULL) {
			return;
		}
		e->imports = grown;
		e->import_capacity = capacity;
	}
	e->imports[e->import_count].texture = texture;
	e->imports[e->import_count].surface = surface;
	e->imports[e->import_count].width = width;
	e->imports[e->import_count].height = height;
	e->imports[e->import_count].stride = stride;
	e->imports[e->import_count].offset = offset;
	e->imports[e->import_count].reference = reference;
	e->imports[e->import_count].render_target = render_target;
	e->import_count++;
}

static struct b2l_eagl_import *
import_for(struct b2l_eagl *e, GLuint texture)
{
	for (unsigned i = 0; texture != 0 && i < e->import_count; i++) {
		if (e->imports[i].texture == texture) {
			return &e->imports[i];
		}
	}
	return NULL;
}

void
b2l_gli_gen_textures(GLIContext e, GLsizei n, GLuint *textures)
{
	ENTER(e);
	CALL_GenTextures(d, (n, textures));
	LEAVE(e);
}

void
b2l_gli_delete_textures(GLIContext e, GLsizei n, const GLuint *textures)
{
	ENTER(e);
	for (GLsizei i = 0; i < n && textures != NULL; i++) {
		forget_import(e, textures[i]);
	}
	CALL_DeleteTextures(d, (n, textures));
	LEAVE(e);
}

void
b2l_gli_bind_texture(GLIContext e, GLenum target, GLuint texture)
{
	ENTER(e);
	if (target == GL_TEXTURE_2D) {
		e->cur_texture = texture;
	}
	CALL_BindTexture(d, (target, texture));
	LEAVE(e);
}

void
b2l_gli_active_texture(GLIContext e, GLenum target)
{
	ENTER(e);
	CALL_ActiveTexture(d, (target));
	LEAVE(e);
}

/* Apple's storage hints and texture ranges are not parameters Mesa knows. */
static bool
tex_parameter_known(GLenum pname)
{
	switch (pname) {
	case GL_TEXTURE_MIN_FILTER:
	case GL_TEXTURE_MAG_FILTER:
	case GL_TEXTURE_WRAP_S:
	case GL_TEXTURE_WRAP_T:
	case GL_TEXTURE_WRAP_R:
	case GL_TEXTURE_BASE_LEVEL:
	case GL_TEXTURE_MAX_LEVEL:
	case GL_TEXTURE_MIN_LOD:
	case GL_TEXTURE_MAX_LOD:
	case GL_TEXTURE_COMPARE_MODE:
	case GL_TEXTURE_COMPARE_FUNC:
	case GL_TEXTURE_SWIZZLE_R:
	case GL_TEXTURE_SWIZZLE_G:
	case GL_TEXTURE_SWIZZLE_B:
	case GL_TEXTURE_SWIZZLE_A:
	case GL_TEXTURE_MAX_ANISOTROPY_EXT:
	case GL_TEXTURE_LOD_BIAS:
		return true;
	default:
		return false;
	}
}

void
b2l_gli_tex_parameteri(GLIContext e, GLenum target, GLenum pname, GLint param)
{
	ENTER(e);
	if (tex_parameter_known(pname)) {
		CALL_TexParameteri(d, (target, pname, param));
	}
	LEAVE(e);
}

void
b2l_gli_tex_parameterf(GLIContext e, GLenum target, GLenum pname, GLfloat param)
{
	ENTER(e);
	if (tex_parameter_known(pname)) {
		CALL_TexParameterf(d, (target, pname, param));
	}
	LEAVE(e);
}

void
b2l_gli_tex_parameteriv(GLIContext e, GLenum target, GLenum pname, const GLint *params)
{
	ENTER(e);
	if (tex_parameter_known(pname)) {
		CALL_TexParameteriv(d, (target, pname, params));
	}
	LEAVE(e);
}

void
b2l_gli_tex_parameterfv(GLIContext e, GLenum target, GLenum pname, const GLfloat *params)
{
	ENTER(e);
	if (tex_parameter_known(pname)) {
		CALL_TexParameterfv(d, (target, pname, params));
	}
	LEAVE(e);
}

void
b2l_gli_get_tex_parameteriv(GLIContext e, GLenum target, GLenum pname, GLint *params)
{
	ENTER(e);
	CALL_GetTexParameteriv(d, (target, pname, params));
	LEAVE(e);
}

/* Apple's GLES takes BGRA data for an RGBA texture; the extension Mesa
 * implements wants the internal format to say BGRA as well. */
static GLenum
internal_format_for(GLenum internalformat, GLenum format)
{
	if (format == GL_BGRA_EXT && (internalformat == GL_RGBA || internalformat == GL_RGBA8 || internalformat == GL_RGB)) {
		return GL_BGRA_EXT;
	}
	return internalformat;
}

static void log_upload_content(struct b2l_eagl *e, struct _glapi_table *d, const char *what, GLsizei width,
    GLsizei height, GLenum format, GLenum type, const GLvoid *pixels);

void
b2l_gli_tex_image2D(GLIContext e, GLenum target, GLint level, GLenum internalformat, GLsizei width, GLsizei height,
    GLint border, GLenum format, GLenum type, const GLvoid *pixels)
{
	ENTER(e);
	e->frame_textures++;
	e->tex2d_calls++;
	if (level == 0 && target == GL_TEXTURE_2D && width * height >= 4096 && e->tex_reports < 12) {
		e->tex_reports++;
		b2l_drm_logf("eagl: texture %dx%d format 0x%x type 0x%x from %s", (int)width, (int)height,
		    (unsigned)format, (unsigned)type, pixels != NULL ? "memory" : "nothing");
	}
	if (level == 0 && target == GL_TEXTURE_2D && e->import_count != 0) {
		/* New storage of its own: whatever surface it had is let go. */
		GLint bound = 0;

		CALL_GetIntegerv(d, (B2L_GL_TEXTURE_BINDING_2D, &bound));
		if (bound > 0) {
			forget_import(e, (GLuint)bound);
		}
	}
	if (level == 0 && target == GL_TEXTURE_2D) {
		log_upload_content(e, d, "texImage", width, height, format, type, pixels);
	}
	CALL_TexImage2D(d, (target, level, (GLint)internal_format_for(internalformat, format), width, height, border,
	    format, type, pixels));
	LEAVE(e);
}

void
b2l_gli_tex_sub_image2D(GLIContext e, GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width,
    GLsizei height, GLenum format, GLenum type, const GLvoid *pixels)
{
	ENTER(e);
	if (target == GL_TEXTURE_2D && level == 0) {
		log_upload_content(e, d, "texSubImage", width, height, format, type, pixels);
	}
	CALL_TexSubImage2D(d, (target, level, xoffset, yoffset, width, height, format, type, pixels));
	LEAVE(e);
}

void
b2l_gli_tex_storage2D(GLIContext e, GLenum target, GLsizei levels, GLenum internalformat, GLsizei width,
    GLsizei height)
{
	ENTER(e);
	CALL_TexStorage2D(d, (target, levels, internalformat, width, height));
	LEAVE(e);
}

void
b2l_gli_compressed_tex_image2D(GLIContext e, GLenum target, GLint level, GLenum internalformat, GLsizei width,
    GLsizei height, GLint border, GLsizei imageSize, const GLvoid *data)
{
	ENTER(e);
	CALL_CompressedTexImage2D(d, (target, level, internalformat, width, height, border, imageSize, data));
	LEAVE(e);
}

void
b2l_gli_compressed_tex_sub_image2D(GLIContext e, GLenum target, GLint level, GLint xoffset, GLint yoffset,
    GLsizei width, GLsizei height, GLenum format, GLsizei imageSize, const GLvoid *data)
{
	ENTER(e);
	CALL_CompressedTexSubImage2D(d, (target, level, xoffset, yoffset, width, height, format, imageSize, data));
	LEAVE(e);
}

void
b2l_gli_copy_tex_image2D(GLIContext e, GLenum target, GLint level, GLenum internalFormat, GLint x, GLint y,
    GLsizei width, GLsizei height, GLint border)
{
	ENTER(e);
	CALL_CopyTexImage2D(d, (target, level, internalFormat, x, y, width, height, border));
	LEAVE(e);
}

void
b2l_gli_copy_tex_sub_image2D(GLIContext e, GLenum target, GLint level, GLint xoffset, GLint yoffset, GLint x,
    GLint y, GLsizei width, GLsizei height)
{
	ENTER(e);
	CALL_CopyTexSubImage2D(d, (target, level, xoffset, yoffset, x, y, width, height));
	LEAVE(e);
}

void
b2l_gli_generate_mipmap_EXT(GLIContext e, GLenum target)
{
	ENTER(e);
	CALL_GenerateMipmap(d, (target));
	LEAVE(e);
}

void
b2l_gli_read_pixels(GLIContext e, GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type,
    GLvoid *pixels)
{
	ENTER(e);
	CALL_ReadPixels(d, (x, y, width, height, format, type, pixels));
	LEAVE(e);
}

/*
 * Framebuffers and renderbuffers.
 */
void
b2l_gli_gen_framebuffers_EXT(GLIContext e, GLsizei n, GLuint *framebuffers)
{
	ENTER(e);
	CALL_GenFramebuffers(d, (n, framebuffers));
	LEAVE(e);
}

void
b2l_gli_delete_framebuffers_EXT(GLIContext e, GLsizei n, const GLuint *framebuffers)
{
	ENTER(e);
	for (GLsizei i = 0; i < n; i++) {
		for (unsigned j = 0; j < (unsigned)(sizeof(e->targets) / sizeof(e->targets[0])); j++) {
			if (e->targets[j].fbo == framebuffers[i]) {
				e->targets[j].fbo = 0;
				e->targets[j].texture = 0;
			}
		}
		if (e->draw_fbo == framebuffers[i]) {
			e->draw_fbo = 0;
		}
	}
	CALL_DeleteFramebuffers(d, (n, framebuffers));
	LEAVE(e);
}

void
b2l_gli_bind_framebuffer_EXT(GLIContext e, GLenum target, GLuint framebuffer)
{
	ENTER(e);
	/* 0x8CA9 is GL_DRAW_FRAMEBUFFER in GLES 3. */
	if ((target == GL_FRAMEBUFFER || target == 0x8CA9) && framebuffer != 0) {
		e->draw_fbo = framebuffer;
	}
	CALL_BindFramebuffer(d, (target, framebuffer));
	LEAVE(e);
}

void
b2l_gli_framebuffer_texture2D_EXT(GLIContext e, GLenum target, GLenum attachment, GLenum textarget, GLuint texture,
    GLint level)
{
	ENTER(e);
	/* The GPU is about to render into this texture. If its storage is a
	 * surface, the kernel has to know: see B2L_BO_TARGET. */
	for (unsigned i = 0; texture != 0 && i < e->import_count; i++) {
		if (e->imports[i].texture == texture) {
			b2l_drm_surface_set_target(b2l_gl_device(), e->imports[i].surface, 1);
			break;
		}
	}
	/* 0x8CE0 is GL_COLOR_ATTACHMENT0. */
	if (attachment == 0x8CE0 && e->draw_fbo != 0) {
		unsigned slot = 0;

		for (unsigned i = 0; i < (unsigned)(sizeof(e->targets) / sizeof(e->targets[0])); i++) {
			if (e->targets[i].fbo == e->draw_fbo) {
				slot = i;
				break;
			}
			if (e->targets[i].fbo == 0) {
				slot = i;
			}
		}
		e->targets[slot].fbo = e->draw_fbo;
		e->targets[slot].texture = texture;
		if (e->target_reports < 8) {
			e->target_reports++;
			b2l_drm_logf("eagl: framebuffer %u draws into texture %u", e->draw_fbo, texture);
		}
	}
	CALL_FramebufferTexture2D(d, (target, attachment, textarget, texture, level));
	LEAVE(e);
}

GLenum
b2l_gli_check_framebuffer_status_EXT(GLIContext e, GLenum target)
{
	GLenum status;

	ENTER(e);
	status = CALL_CheckFramebufferStatus(d, (target));
	LEAVE(e);
	return status;
}

void
b2l_gli_gen_renderbuffers_EXT(GLIContext e, GLsizei n, GLuint *renderbuffers)
{
	ENTER(e);
	CALL_GenRenderbuffers(d, (n, renderbuffers));
	LEAVE(e);
}

void
b2l_gli_delete_renderbuffers_EXT(GLIContext e, GLsizei n, const GLuint *renderbuffers)
{
	ENTER(e);
	CALL_DeleteRenderbuffers(d, (n, renderbuffers));
	LEAVE(e);
}

void
b2l_gli_bind_renderbuffer_EXT(GLIContext e, GLenum target, GLuint renderbuffer)
{
	ENTER(e);
	CALL_BindRenderbuffer(d, (target, renderbuffer));
	LEAVE(e);
}

void
b2l_gli_renderbuffer_storage_EXT(GLIContext e, GLenum target, GLenum internalformat, GLsizei width, GLsizei height)
{
	ENTER(e);
	CALL_RenderbufferStorage(d, (target, internalformat, width, height));
	LEAVE(e);
}

void
b2l_gli_framebuffer_renderbuffer_EXT(GLIContext e, GLenum target, GLenum attachment, GLenum renderbuffertarget,
    GLuint renderbuffer)
{
	ENTER(e);
	CALL_FramebufferRenderbuffer(d, (target, attachment, renderbuffertarget, renderbuffer));
	LEAVE(e);
}

/*
 * Vertex data and drawing. Core Animation draws from client memory.
 */
void
b2l_gli_vertex_attrib_pointer_ARB(GLIContext e, GLuint index, GLint size, GLenum type, GLboolean normalized,
    GLsizei stride, const GLvoid *pointer)
{
	ENTER(e);
	CALL_VertexAttribPointer(d, (index, size, type, normalized, stride, pointer));
	LEAVE(e);
}

void
b2l_gli_enable_vertex_attrib_array_ARB(GLIContext e, GLuint index)
{
	ENTER(e);
	CALL_EnableVertexAttribArray(d, (index));
	LEAVE(e);
}

void
b2l_gli_disable_vertex_attrib_array_ARB(GLIContext e, GLuint index)
{
	ENTER(e);
	CALL_DisableVertexAttribArray(d, (index));
	LEAVE(e);
}

void
b2l_gli_vertex_attrib4f_ARB(GLIContext e, GLuint index, GLfloat x, GLfloat y, GLfloat z, GLfloat w)
{
	ENTER(e);
	CALL_VertexAttrib4fARB(d, (index, x, y, z, w));
	LEAVE(e);
}

void
b2l_gli_vertex_attrib4fv_ARB(GLIContext e, GLuint index, const GLfloat *v)
{
	ENTER(e);
	CALL_VertexAttrib4fvARB(d, (index, v));
	LEAVE(e);
}

void
b2l_gli_gen_buffers(GLIContext e, GLsizei n, GLuint *buffers)
{
	ENTER(e);
	CALL_GenBuffers(d, (n, buffers));
	LEAVE(e);
}

void
b2l_gli_delete_buffers(GLIContext e, GLsizei n, const GLuint *buffers)
{
	ENTER(e);
	CALL_DeleteBuffers(d, (n, buffers));
	LEAVE(e);
}

void
b2l_gli_bind_buffer(GLIContext e, GLenum target, GLuint buffer)
{
	ENTER(e);
	CALL_BindBuffer(d, (target, buffer));
	LEAVE(e);
}

void
b2l_gli_buffer_data(GLIContext e, GLenum target, GLsizeiptrARB size, const GLvoid *data, GLenum usage)
{
	ENTER(e);
	CALL_BufferData(d, (target, size, data, usage));
	LEAVE(e);
}

void
b2l_gli_buffer_sub_data(GLIContext e, GLenum target, GLintptrARB offset, GLsizeiptrARB size, const GLvoid *data)
{
	ENTER(e);
	CALL_BufferSubData(d, (target, offset, size, data));
	LEAVE(e);
}

/* A draw whose bound texture is a surface, for the frame line. */
static void
sampled_draw(struct b2l_eagl *e)
{
	struct b2l_eagl_import *import = import_for(e, e->cur_texture);

	if (import == NULL) {
		return;
	}
	e->frame_sampled_draws++;
	for (unsigned i = 0; i < e->frame_sampled_count; i++) {
		if (e->frame_sampled_surfaces[i] == import->surface) {
			return;
		}
	}
	if (e->frame_sampled_count < sizeof(e->frame_sampled_surfaces) / sizeof(e->frame_sampled_surfaces[0])) {
		e->frame_sampled_surfaces[e->frame_sampled_count++] = import->surface;
	}
}

static GLuint framebuffer_texture(struct b2l_eagl *e, GLuint fbo);

/* Which target each draw went to, for the frame line. */
static void
count_target(struct b2l_eagl *e)
{
	for (unsigned i = 0; i < e->frame_target_count; i++) {
		if (e->frame_targets[i].fbo == e->draw_fbo) {
			e->frame_targets[i].draws++;
			return;
		}
	}
	if (e->frame_target_count < sizeof(e->frame_targets) / sizeof(e->frame_targets[0])) {
		struct b2l_eagl_import *import = import_for(e, framebuffer_texture(e, e->draw_fbo));

		e->frame_targets[e->frame_target_count].fbo = e->draw_fbo;
		e->frame_targets[e->frame_target_count].surface = import != NULL ? import->surface : 0;
		e->frame_targets[e->frame_target_count].draws = 1;
		e->frame_target_count++;
	}
}

void
b2l_gli_draw_arrays(GLIContext e, GLenum mode, GLint first, GLsizei count)
{
	ENTER(e);
	e->stats.draws++;
	e->frame_draws++;
	if (count > 0) {
		e->frame_vertices += (uint64_t)count;
	}
	sampled_draw(e);
	count_target(e);
	CALL_DrawArrays(d, (mode, first, count));
	LEAVE(e);
}

void
b2l_gli_draw_elements(GLIContext e, GLenum mode, GLsizei count, GLenum type, const GLvoid *indices)
{
	ENTER(e);
	e->stats.draws++;
	e->frame_draws++;
	if (count > 0) {
		e->frame_vertices += (uint64_t)count;
	}
	sampled_draw(e);
	count_target(e);
	CALL_DrawElements(d, (mode, count, type, indices));
	LEAVE(e);
}

/*
 * Flushing and fences.
 */
void
b2l_gli_flush(GLIContext e)
{
	ENTER(e);
	e->stats.flushes++;
	CALL_Flush(d, ());
	LEAVE(e);
}

void
b2l_gli_finish(GLIContext e)
{
	ENTER(e);
	e->stats.flushes++;
	CALL_Finish(d, ());
	LEAVE(e);
}

/* "Finish this object": everything is finished, which includes it. */
void
b2l_gli_finish_object_APPLE(GLIContext e, GLenum object, GLuint name)
{
	ENTER(e);
	e->stats.flushes++;
	CALL_Finish(d, ());
	LEAVE(e);
}

void
b2l_gli_flush_render_APPLE(GLIContext e)
{
	ENTER(e);
	CALL_Flush(d, ());
	LEAVE(e);
}

void
b2l_gli_finish_render_APPLE(GLIContext e)
{
	ENTER(e);
	CALL_Finish(d, ());
	LEAVE(e);
}

GLsync
b2l_gli_fence_sync(GLIContext e, GLenum condition, GLbitfield flags)
{
	GLsync sync;

	ENTER(e);
	sync = CALL_FenceSync(d, (condition, flags));
	LEAVE(e);
	return sync;
}

void
b2l_gli_delete_sync(GLIContext e, GLsync sync)
{
	ENTER(e);
	CALL_DeleteSync(d, (sync));
	LEAVE(e);
}

GLenum
b2l_gli_client_wait_sync(GLIContext e, GLsync sync, GLbitfield flags, GLuint64 timeout)
{
	GLenum result;

	ENTER(e);
	result = CALL_ClientWaitSync(d, (sync, flags, timeout));
	LEAVE(e);
	return result;
}

/* Debug labels and markers: accepted and dropped. */
void
b2l_gli_label_object_EXT(GLIContext e, GLenum type, GLuint object, GLsizei length, const GLchar *label)
{
	(void)e; (void)type; (void)object; (void)length; (void)label;
}

void
b2l_gli_insert_event_marker_EXT(GLIContext e, GLsizei length, const GLchar *marker)
{
	(void)e; (void)length; (void)marker;
}

void
b2l_gli_push_group_marker_EXT(GLIContext e, GLsizei length, const GLchar *marker)
{
	(void)e; (void)length; (void)marker;
}

void
b2l_gli_pop_group_marker_EXT(GLIContext e)
{
	(void)e;
}

/*
 * Shaders and programs. The ARB interface has one handle type for both;
 * OpenGL ES has two sets of calls, so each call first finds out which the
 * handle is. Mesa numbers shaders and programs from one counter, so a name
 * is never both.
 */
#define NAME(handle)    ((GLuint)(uintptr_t)(handle))
#define HANDLE(name)    ((GLhandleARB)(uintptr_t)(name))

static struct b2l_eagl_shader *
shader_slot(struct b2l_eagl *e, GLuint name)
{
	for (unsigned i = 0; i < B2L_EAGL_MAX_SHADERS; i++) {
		if (e->shaders[i].name == name) {
			return &e->shaders[i];
		}
	}
	return NULL;
}

static void
shader_forget(struct b2l_eagl *e, GLuint name)
{
	struct b2l_eagl_shader *slot = name != 0 ? shader_slot(e, name) : NULL;

	if (slot != NULL) {
		free(slot->source);
		memset(slot, 0, sizeof(*slot));
	}
}

GLhandleARB
b2l_gli_create_shader_object_ARB(GLIContext e, GLenum shaderType)
{
	GLuint name;

	ENTER(e);
	name = CALL_CreateShader(d, (shaderType));
	if (name != 0) {
		struct b2l_eagl_shader *slot = shader_slot(e, 0);

		if (slot != NULL) {
			slot->name = name;
			slot->type = shaderType;
		}
	}
	LEAVE(e);
	return HANDLE(name);
}

GLhandleARB
b2l_gli_create_program_object_ARB(GLIContext e)
{
	GLuint name;

	ENTER(e);
	name = CALL_CreateProgram(d, ());
	LEAVE(e);
	return HANDLE(name);
}

void
b2l_gli_delete_object_ARB(GLIContext e, GLhandleARB obj)
{
	ENTER(e);
	if (CALL_IsProgram(d, (NAME(obj)))) {
		CALL_DeleteProgram(d, (NAME(obj)));
	} else {
		shader_forget(e, NAME(obj));
		CALL_DeleteShader(d, (NAME(obj)));
	}
	LEAVE(e);
}

/* The pieces joined, with the one spelling Mesa's compiler rejects that
 * Apple's accepts ("1.h" for a float) put right. */
static char *
join_source(GLsizei count, const GLcharARB *const *string, const GLint *length)
{
	size_t total = 0;
	char *joined, *at;

	for (GLsizei i = 0; i < count; i++) {
		if (string[i] != NULL) {
			total += length != NULL && length[i] >= 0 ? (size_t)length[i] : strlen(string[i]);
		}
	}
	joined = at = malloc(total + 1);
	if (joined == NULL) {
		return NULL;
	}
	for (GLsizei i = 0; i < count; i++) {
		if (string[i] != NULL) {
			size_t n = length != NULL && length[i] >= 0 ? (size_t)length[i] : strlen(string[i]);

			memcpy(at, string[i], n);
			at += n;
		}
	}
	*at = 0;
	for (char *p = joined; (p = strstr(p, "1.h")) != NULL; p += 3) {
		const char after = p[3];
		const char before = p > joined ? p[-1] : ' ';

		if ((before == ' ' || before == ',' || before == '(') && (after == ')' || after == ',' || after == ' ' || after == ';')) {
			p[2] = '0';
		}
	}
	return joined;
}

void
b2l_gli_shader_source_ARB(GLIContext e, GLhandleARB shaderObj, GLsizei count, const GLcharARB *const *string,
    const GLint *length)
{
	ENTER(e);
	char *source = count > 0 && string != NULL ? join_source(count, string, length) : NULL;

	if (source != NULL) {
		const GLchar *text = source;
		struct b2l_eagl_shader *slot = shader_slot(e, NAME(shaderObj));

		CALL_ShaderSource(d, (NAME(shaderObj), 1, &text, NULL));
		if (slot != NULL) {
			free(slot->source);
			slot->source = source;
		} else {
			free(source);
		}
	}
	LEAVE(e);
}

static GLint
shader_status(struct _glapi_table *d, GLuint name, char **log)
{
	GLint ok = 0, length = 0;

	CALL_GetShaderiv(d, (name, GL_COMPILE_STATUS, &ok));
	*log = NULL;
	if (!ok) {
		CALL_GetShaderiv(d, (name, GL_INFO_LOG_LENGTH, &length));
		*log = calloc(1, (size_t)(length > 0 ? length : 0) + 1);
		if (*log != NULL && length > 0) {
			CALL_GetShaderInfoLog(d, (name, length, NULL, *log));
		}
	}
	return ok;
}

/*
 * The d200p fork reported that Core Animation's generator can use a sample
 * variable sN without the line that fills it. When the compiler says exactly
 * that ("`sN' undeclared"), add what every other of its shaders has for a
 * texture: the sampler, the coordinate, and "sN = texture2D(textureN,
 * texcoordN_0)" as the first statement of main(). The result must compile,
 * or the shader stays failed.
 */
static char *
repair_fragment(const char *source, const char *log)
{
	const char *hit = strstr(log, "' undeclared"), *main_at, *brace;
	char unit, sampler[40], coordinate[40], prologue[160], declarations[200];
	size_t before;
	char *repaired;

	if (hit == NULL || hit - log < 3 || hit[-2] != 's' || hit[-1] < '0' || hit[-1] > '7' || hit[-3] != '`') {
		return NULL;
	}
	unit = hit[-1];
	main_at = strstr(source, "void main");
	brace = main_at != NULL ? strchr(main_at, '{') : NULL;
	if (brace == NULL) {
		return NULL;
	}
	snprintf(sampler, sizeof(sampler), " texture%c;", unit);
	snprintf(coordinate, sizeof(coordinate), " texcoord%c_0;", unit);
	snprintf(declarations, sizeof(declarations), "%s%c;\n%s%c_0;\n",
	    strstr(source, sampler) != NULL ? "//" : "uniform lowp sampler2D texture", unit,
	    strstr(source, coordinate) != NULL ? "//" : "varying highp vec2 texcoord", unit);
	snprintf(prologue, sizeof(prologue), "\n  lowp vec4 s%c = texture2D(texture%c, texcoord%c_0);\n", unit, unit, unit);
	before = (size_t)(main_at - source);
	repaired = calloc(1, strlen(source) + strlen(declarations) + strlen(prologue) + 1);
	if (repaired == NULL) {
		return NULL;
	}
	memcpy(repaired, source, before);
	strcpy(repaired + before, declarations);
	strncat(repaired, main_at, (size_t)(brace + 1 - main_at));
	strcat(repaired, prologue);
	strcat(repaired, brace + 1);
	return repaired;
}

void
b2l_gli_compile_shader_ARB(GLIContext e, GLhandleARB shaderObj)
{
	ENTER(e);
	const GLuint name = NAME(shaderObj);
	struct b2l_eagl_shader *slot = shader_slot(e, name);
	char *log = NULL;

	e->stats.shaders++;
	CALL_CompileShader(d, (name));
	if (!shader_status(d, name, &log)) {
		char *repaired = slot != NULL && slot->source != NULL && slot->type == GL_FRAGMENT_SHADER && log != NULL ?
		    repair_fragment(slot->source, log) : NULL;
		bool fixed = false;

		if (repaired != NULL) {
			const GLchar *text = repaired;
			char *second = NULL;

			CALL_ShaderSource(d, (name, 1, &text, NULL));
			CALL_CompileShader(d, (name));
			fixed = shader_status(d, name, &second) != 0;
			free(second);
		}
		if (fixed) {
			e->stats.shaders_repaired++;
		} else {
			e->stats.shaders_failed++;
		}
		if (e->shader_reports < B2L_EAGL_REPORTS) {
			e->shader_reports++;
			b2l_drm_logf("eagl: shader %u (%s) did not compile%s", name,
			    slot != NULL && slot->type == GL_FRAGMENT_SHADER ? "fragment" : "vertex",
			    fixed ? "; compiled after adding its missing sample" : "");
			if (log != NULL) {
				log_text("log", log);
			}
			if (slot != NULL && slot->source != NULL) {
				log_text("src", slot->source);
			}
		}
		free(repaired);
	} else if ((e->options & B2L_EAGL_OPTION_LOG_SHADERS) && slot != NULL && slot->source != NULL &&
	    e->shader_reports < B2L_EAGL_REPORTS) {
		e->shader_reports++;
		b2l_drm_logf("eagl: shader %u compiled", name);
		log_text("src", slot->source);
	}
	free(log);
	/* The source is kept only until the shader has been compiled. */
	if (slot != NULL) {
		free(slot->source);
		slot->source = NULL;
	}
	LEAVE(e);
}

void
b2l_gli_attach_object_ARB(GLIContext e, GLhandleARB containerObj, GLhandleARB obj)
{
	ENTER(e);
	CALL_AttachShader(d, (NAME(containerObj), NAME(obj)));
	LEAVE(e);
}

void
b2l_gli_detach_object_ARB(GLIContext e, GLhandleARB containerObj, GLhandleARB attachedObj)
{
	ENTER(e);
	CALL_DetachShader(d, (NAME(containerObj), NAME(attachedObj)));
	LEAVE(e);
}

void
b2l_gli_link_program_ARB(GLIContext e, GLhandleARB programObj)
{
	ENTER(e);
	GLint ok = 0, length = 0;

	CALL_LinkProgram(d, (NAME(programObj)));
	CALL_GetProgramiv(d, (NAME(programObj), GL_LINK_STATUS, &ok));
	if (!ok) {
		e->stats.shaders_failed++;
		if (e->shader_reports < B2L_EAGL_REPORTS) {
			char *log;

			e->shader_reports++;
			CALL_GetProgramiv(d, (NAME(programObj), GL_INFO_LOG_LENGTH, &length));
			log = calloc(1, (size_t)(length > 0 ? length : 0) + 1);
			if (log != NULL && length > 0) {
				CALL_GetProgramInfoLog(d, (NAME(programObj), length, NULL, log));
			}
			b2l_drm_logf("eagl: program %u did not link", NAME(programObj));
			if (log != NULL) {
				log_text("log", log);
			}
			free(log);
		}
	}
	LEAVE(e);
}

void
b2l_gli_validate_program_ARB(GLIContext e, GLhandleARB programObj)
{
	ENTER(e);
	CALL_ValidateProgram(d, (NAME(programObj)));
	LEAVE(e);
}

void
b2l_gli_use_program_object_ARB(GLIContext e, GLhandleARB programObj)
{
	ENTER(e);
	CALL_UseProgram(d, (NAME(programObj)));
	LEAVE(e);
}

void
b2l_gli_get_object_parameteriv_ARB(GLIContext e, GLhandleARB obj, GLenum pname, GLint *params)
{
	ENTER(e);
	if (CALL_IsProgram(d, (NAME(obj)))) {
		CALL_GetProgramiv(d, (NAME(obj), pname, params));
	} else {
		CALL_GetShaderiv(d, (NAME(obj), pname, params));
	}
	LEAVE(e);
}

void
b2l_gli_get_info_log_ARB(GLIContext e, GLhandleARB obj, GLsizei maxLength, GLsizei *length, GLcharARB *infoLog)
{
	ENTER(e);
	if (CALL_IsProgram(d, (NAME(obj)))) {
		CALL_GetProgramInfoLog(d, (NAME(obj), maxLength, length, infoLog));
	} else {
		CALL_GetShaderInfoLog(d, (NAME(obj), maxLength, length, infoLog));
	}
	LEAVE(e);
}

void
b2l_gli_get_shader_precision_format(GLIContext e, GLenum shadertype, GLenum precisiontype, GLint *range,
    GLint *precision)
{
	ENTER(e);
	CALL_GetShaderPrecisionFormat(d, (shadertype, precisiontype, range, precision));
	LEAVE(e);
}

GLint
b2l_gli_get_uniform_location_ARB(GLIContext e, GLhandleARB programObj, const GLcharARB *name)
{
	GLint location;

	ENTER(e);
	location = CALL_GetUniformLocation(d, (NAME(programObj), name));
	LEAVE(e);
	return location;
}

GLint
b2l_gli_get_attrib_location_ARB(GLIContext e, GLhandleARB programObj, const GLcharARB *name)
{
	GLint location;

	ENTER(e);
	location = CALL_GetAttribLocation(d, (NAME(programObj), name));
	LEAVE(e);
	return location;
}

void
b2l_gli_bind_attrib_location_ARB(GLIContext e, GLhandleARB programObj, GLuint index, const GLcharARB *name)
{
	ENTER(e);
	CALL_BindAttribLocation(d, (NAME(programObj), index, name));
	LEAVE(e);
}

void
b2l_gli_uniform1i_ARB(GLIContext e, GLint location, GLint v0)
{
	ENTER(e);
	CALL_Uniform1i(d, (location, v0));
	LEAVE(e);
}

void
b2l_gli_uniform2i_ARB(GLIContext e, GLint location, GLint v0, GLint v1)
{
	ENTER(e);
	CALL_Uniform2i(d, (location, v0, v1));
	LEAVE(e);
}

void
b2l_gli_uniform1f_ARB(GLIContext e, GLint location, GLfloat v0)
{
	ENTER(e);
	CALL_Uniform1f(d, (location, v0));
	LEAVE(e);
}

void
b2l_gli_uniform2f_ARB(GLIContext e, GLint location, GLfloat v0, GLfloat v1)
{
	ENTER(e);
	CALL_Uniform2f(d, (location, v0, v1));
	LEAVE(e);
}

void
b2l_gli_uniform3f_ARB(GLIContext e, GLint location, GLfloat v0, GLfloat v1, GLfloat v2)
{
	ENTER(e);
	CALL_Uniform3f(d, (location, v0, v1, v2));
	LEAVE(e);
}

void
b2l_gli_uniform4f_ARB(GLIContext e, GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3)
{
	ENTER(e);
	CALL_Uniform4f(d, (location, v0, v1, v2, v3));
	LEAVE(e);
}

void
b2l_gli_uniform1iv_ARB(GLIContext e, GLint location, GLsizei count, const GLint *value)
{
	ENTER(e);
	CALL_Uniform1iv(d, (location, count, value));
	LEAVE(e);
}

void
b2l_gli_uniform1fv_ARB(GLIContext e, GLint location, GLsizei count, const GLfloat *value)
{
	ENTER(e);
	CALL_Uniform1fv(d, (location, count, value));
	LEAVE(e);
}

void
b2l_gli_uniform2fv_ARB(GLIContext e, GLint location, GLsizei count, const GLfloat *value)
{
	ENTER(e);
	CALL_Uniform2fv(d, (location, count, value));
	LEAVE(e);
}

void
b2l_gli_uniform3fv_ARB(GLIContext e, GLint location, GLsizei count, const GLfloat *value)
{
	ENTER(e);
	CALL_Uniform3fv(d, (location, count, value));
	LEAVE(e);
}

void
b2l_gli_uniform4fv_ARB(GLIContext e, GLint location, GLsizei count, const GLfloat *value)
{
	ENTER(e);
	CALL_Uniform4fv(d, (location, count, value));
	LEAVE(e);
}

void
b2l_gli_uniform_matrix2fv_ARB(GLIContext e, GLint location, GLsizei count, GLboolean transpose, const GLfloat *value)
{
	ENTER(e);
	CALL_UniformMatrix2fv(d, (location, count, transpose, value));
	LEAVE(e);
}

void
b2l_gli_uniform_matrix3fv_ARB(GLIContext e, GLint location, GLsizei count, GLboolean transpose, const GLfloat *value)
{
	ENTER(e);
	CALL_UniformMatrix3fv(d, (location, count, transpose, value));
	LEAVE(e);
}

void
b2l_gli_uniform_matrix4fv_ARB(GLIContext e, GLint location, GLsizei count, GLboolean transpose, const GLfloat *value)
{
	ENTER(e);
	CALL_UniformMatrix4fv(d, (location, count, transpose, value));
	LEAVE(e);
}

/*
 * The table.
 */
#define B2L_GLI_STUB(index, name) \
	static uintptr_t b2l_gli_stub_##index(struct b2l_eagl *e) { return b2l_eagl_unimplemented(e, index, #name); }
B2L_GLI_ENTRIES(B2L_GLI_STUB)
B2L_GLI_TAIL(B2L_GLI_STUB)

static void
build_table(struct b2l_eagl *e)
{
	e->macro[0] = e;
#define B2L_GLI_SET_STUB(index, name)   e->macro[1 + index] = (void *)b2l_gli_stub_##index;
	B2L_GLI_ENTRIES(B2L_GLI_SET_STUB)
	B2L_GLI_TAIL(B2L_GLI_SET_STUB)
#define B2L_GLI_SET(index, name)        e->macro[1 + index] = (void *)b2l_gli_##name;
	B2L_GLI_IMPLEMENTED(B2L_GLI_SET)
}

/*
 * Surfaces as textures.
 */
static enum pipe_format
plane_format(uint32_t pixel_format, uint32_t plane, uint32_t plane_count)
{
	switch (pixel_format) {
	case 0x42475241:        /* 'BGRA' */
		return PIPE_FORMAT_B8G8R8A8_UNORM;
	case 0x52474241:        /* 'RGBA' */
		return PIPE_FORMAT_R8G8B8A8_UNORM;
	case 0x52476841:        /* 'RGhA', half float */
		return PIPE_FORMAT_R16G16B16A16_FLOAT;
	case 0x4c303038:        /* 'L008' */
		return PIPE_FORMAT_L8_UNORM;
	case 0x41303038:        /* 'A008' */
		return PIPE_FORMAT_A8_UNORM;
	case 0x4c413038:        /* 'LA08' */
		return PIPE_FORMAT_L8A8_UNORM;
	case 0x34323076:        /* '420v' */
	case 0x34323066:        /* '420f' */
		if (plane_count == 2) {
			return plane == 0 ? PIPE_FORMAT_R8_UNORM : PIPE_FORMAT_R8G8_UNORM;
		}
		return PIPE_FORMAT_NONE;
	default:
		return PIPE_FORMAT_NONE;
	}
}

/* The GL upload that matches a plane, for surfaces the GPU cannot use in place. */
static bool
upload_format(enum pipe_format format, GLenum *internal, GLenum *external, GLenum *type, unsigned *bytes)
{
	switch (format) {
	case PIPE_FORMAT_B8G8R8A8_UNORM:
		*internal = GL_BGRA_EXT; *external = GL_BGRA_EXT; *type = GL_UNSIGNED_BYTE; *bytes = 4;
		return true;
	case PIPE_FORMAT_R8G8B8A8_UNORM:
		*internal = GL_RGBA; *external = GL_RGBA; *type = GL_UNSIGNED_BYTE; *bytes = 4;
		return true;
	case PIPE_FORMAT_R16G16B16A16_FLOAT:
		*internal = GL_RGBA16F; *external = GL_RGBA; *type = GL_HALF_FLOAT; *bytes = 8;
		return true;
	case PIPE_FORMAT_L8_UNORM:
		*internal = GL_LUMINANCE; *external = GL_LUMINANCE; *type = GL_UNSIGNED_BYTE; *bytes = 1;
		return true;
	case PIPE_FORMAT_A8_UNORM:
		*internal = GL_ALPHA; *external = GL_ALPHA; *type = GL_UNSIGNED_BYTE; *bytes = 1;
		return true;
	case PIPE_FORMAT_L8A8_UNORM:
		*internal = GL_LUMINANCE_ALPHA; *external = GL_LUMINANCE_ALPHA; *type = GL_UNSIGNED_BYTE; *bytes = 2;
		return true;
	case PIPE_FORMAT_R8_UNORM:
		*internal = GL_R8; *external = GL_RED; *type = GL_UNSIGNED_BYTE; *bytes = 1;
		return true;
	case PIPE_FORMAT_R8G8_UNORM:
		*internal = GL_RG8; *external = GL_RG; *type = GL_UNSIGNED_BYTE; *bytes = 2;
		return true;
	default:
		return false;
	}
}

/* A copy of the plane as the bound texture's own storage. The texture no
 * longer follows the surface, and rendering into it does not reach the
 * surface: good enough for a layer's contents, wrong for a render target. */
static int
upload_plane(struct b2l_eagl *e, struct _glapi_table *d, GLenum target, void *surface,
    const struct b2l_eagl_surface *info, unsigned plane, enum pipe_format format)
{
	GLenum internal, external, type;
	unsigned bytes;
	void *base = NULL;

	if (!upload_format(format, &internal, &external, &type, &bytes) || e->surface_ops.lock == NULL ||
	    e->surface_ops.lock(surface, &base) != 0 || base == NULL) {
		return ENOTSUP;
	}
	CALL_PixelStorei(d, (GL_UNPACK_ALIGNMENT, 1));
	CALL_PixelStorei(d, (GL_UNPACK_ROW_LENGTH, (GLint)(info->plane[plane].stride / bytes)));
	CALL_TexImage2D(d, (target, 0, (GLint)internal, (GLsizei)info->plane[plane].width,
	    (GLsizei)info->plane[plane].height, 0, external, type, (const uint8_t *)base + info->plane[plane].offset));
	CALL_PixelStorei(d, (GL_UNPACK_ROW_LENGTH, 0));
	CALL_PixelStorei(d, (GL_UNPACK_ALIGNMENT, 4));
	e->surface_ops.unlock(surface);
	return CALL_GetError(d, ()) == GL_NO_ERROR ? 0 : EINVAL;
}

/* An 8x8 grid of a surface's memory, read by the CPU. The cache lines are
 * invalidated first: the GPU wrote this if it is a render target, or another
 * process wrote it if it is a sampled surface. This is the same memory the
 * kernel copies to the panel, so it needs no GL state to be believed. */
static void
invalidate_line(const void *at)
{
#if defined(__aarch64__)
	__asm__ volatile ("dc civac, %0" : : "r"(at));
#else
	(void)at;
#endif
}

static void
sample_grid(const uint8_t *base, uint32_t width, uint32_t height, uint32_t stride, uint32_t offset,
    unsigned *nonblack, unsigned *brightest)
{
	unsigned count = 0, peak = 0;

	*nonblack = *brightest = 0;
	for (unsigned gy = 0; gy < 8; gy++) {
		for (unsigned gx = 0; gx < 8; gx++) {
			const uint8_t *at = base + (size_t)offset +
			    (size_t)((2 * gy + 1) * height / 16) * stride +
			    (size_t)((2 * gx + 1) * width / 16) * 4;
			uint32_t px;
			unsigned value;

			invalidate_line(at);
			memcpy(&px, at, 4);
			value = px & 0xff;
			if (((px >> 8) & 0xff) > value) value = (px >> 8) & 0xff;
			if (((px >> 16) & 0xff) > value) value = (px >> 16) & 0xff;
			if (value > 8) count++;
			if (value > peak) peak = value;
		}
	}
	*nonblack = count;
	*brightest = peak;
}

static bool
sample_plane(struct b2l_eagl *e, void *reference, uint32_t width, uint32_t height, uint32_t stride,
    uint32_t offset, unsigned *nonblack, unsigned *brightest)
{
	void *base = NULL;
	unsigned count = 0, peak = 0;

	*nonblack = *brightest = 0;
	if (width == 0 || height == 0 || stride < (uint64_t)width * 4 || e->surface_ops.lock == NULL ||
	    e->surface_ops.lock(reference, &base) != 0 || base == NULL) {
		return false;
	}
	sample_grid(base, width, height, stride, offset, &count, &peak);
#if defined(__aarch64__)
	__asm__ volatile ("dsb sy" ::: "memory");
#endif
	e->surface_ops.unlock(reference);
	*nonblack = count;
	*brightest = peak;
	return true;
}

/* What a layer upload is about to hand the GPU. A black source here means the
 * window was composed from an empty surface; content here with a black window
 * means the upload or the draw dropped it. */
static void
log_upload_content(struct b2l_eagl *e, struct _glapi_table *d, const char *what, GLsizei width, GLsizei height,
    GLenum format, GLenum type, const GLvoid *pixels)
{
	GLint row_length = 0;
	unsigned nonblack = 0, brightest = 0;
	uint32_t stride;

	if (pixels == NULL || type != GL_UNSIGNED_BYTE || (format != GL_RGBA && format != GL_BGRA_EXT) ||
	    width < 256 || height < 256) {
		return;
	}
	e->upload_checks++;
	if (e->upload_checks > 8 && (e->upload_checks % 30) != 0) {
		return;
	}
	CALL_GetIntegerv(d, (B2L_GL_UNPACK_ROW_LENGTH, &row_length));
	stride = (uint32_t)(row_length > 0 ? row_length : width) * 4;
	sample_grid(pixels, (uint32_t)width, (uint32_t)height, stride, 0, &nonblack, &brightest);
#if defined(__aarch64__)
	__asm__ volatile ("dsb sy" ::: "memory");
#endif
	b2l_drm_logf("eagl: %s content #%llu %dx%d format 0x%x nonblack %u/64 brightest %u",
	    what, (unsigned long long)e->upload_checks, (int)width, (int)height, (unsigned)format, nonblack, brightest);
}

/* What the CPU wrote into a surface at the moment the GPU is told to use it.
 * A black sample here means the surface was black before the GPU touched it;
 * content here with a black frame means the GPU read stale memory. */
static void
log_surface_content(struct b2l_eagl *e, void *surface, const struct b2l_eagl_surface *info, unsigned plane,
    const char *what)
{
	uint32_t width = info->plane[plane].width, height = info->plane[plane].height;
	unsigned nonblack = 0, brightest = 0;
	bool verbose;

	e->content_checks++;
	/* Whole-screen surfaces are sampled a few times a second; the small
	 * ones (icons, status bar) once, if the report budget allows. */
	verbose = width >= 512 ? (e->content_checks % 24) == 0 : e->surface_reports < B2L_EAGL_REPORTS;
	if (!verbose) {
		return;
	}
	if (sample_plane(e, surface, width, height, info->plane[plane].stride, info->plane[plane].offset,
	    &nonblack, &brightest)) {
		b2l_drm_logf("eagl: %s content #%llu surface %u %ux%u nonblack %u/64 brightest %u",
		    what, (unsigned long long)e->content_checks, info->id, width, height, nonblack, brightest);
	}
}

static int
surface_texture(struct b2l_eagl *e, GLenum target, void *surface, unsigned plane, bool render_target,
    const char *what)
{
	struct b2l_eagl_surface info;
	struct b2l_gl_plane p;
	enum pipe_format format;
	GLint bound = 0;
	int error;

	ENTER(e);
	memset(&info, 0, sizeof(info));
	if (target != GL_TEXTURE_2D || surface == NULL || e->surface_ops.describe == NULL ||
	    e->surface_ops.describe(surface, &info) != 0 || plane >= info.plane_count ||
	    plane >= B2L_EAGL_MAX_PLANES) {
		error = EINVAL;
		goto out;
	}
	format = plane_format(info.pixel_format, plane, info.plane_count);
	if (format == PIPE_FORMAT_NONE && info.pixel_format == 0 && info.plane_count == 1) {
		/* Icon and template layers are sometimes created without an
		 * IOSurfacePixelFormat even though their memory is four-byte
		 * pixels: Settings rows at 87x87/348, status items at
		 * 28x28/128, 38x37/160, 50x50/224, 53x53/224 and 81x81/352
		 * (rows padded to 16 or 32 bytes). Refusing them left the
		 * texture at its default, which samples as an opaque black
		 * square. Four bytes per element is BGRA, as every other
		 * four-byte layer here. */
		uint32_t w = info.plane[plane].width, stride = info.plane[plane].stride;
		uint32_t element = info.plane[plane].bytes_per_element;
		if ((element == 0 || element == 4) && w != 0 && stride >= (uint64_t)w * 4) {
			format = PIPE_FORMAT_B8G8R8A8_UNORM;
			if (e->surface_reports < B2L_EAGL_REPORTS) {
				e->surface_reports++;
				b2l_drm_logf("eagl: surface %u %ux%u bpr %u has no pixel format; using BGRA",
				    info.id, w, info.plane[plane].height, stride);
			}
		}
	}
	if (format == PIPE_FORMAT_NONE) {
		error = ENOTSUP;
		goto out;
	}
	CALL_GetIntegerv(d, (B2L_GL_TEXTURE_BINDING_2D, &bound));
	if (bound <= 0) {
		error = EINVAL;
		goto out;
	}
	while (CALL_GetError(d, ()) != GL_NO_ERROR) {
	}
	p.surface = info.id;
	p.width = info.plane[plane].width;
	p.height = info.plane[plane].height;
	p.stride = info.plane[plane].stride;
	p.offset = info.plane[plane].offset;
	p.format = (uint32_t)format;
	error = ((e->options & B2L_EAGL_OPTION_NO_IMPORT) && !render_target) ? ENOTSUP : b2l_gl_tex_plane(e->gl, target, &p);
	if (error == 0) {
		remember_import(e, (GLuint)bound, info.id, info.plane[plane].width, info.plane[plane].height,
		    info.plane[plane].stride, info.plane[plane].offset, surface, render_target);
		if (render_target) {
			b2l_drm_surface_set_target(b2l_gl_device(), info.id, 1);
		}
		e->stats.surfaces_attached++;
		if ((render_target && info.plane[plane].width >= 512) || e->surface_reports < B2L_EAGL_REPORTS) {
			e->surface_reports++;
			b2l_drm_logf("eagl: %s surface %u %ux%u plane %u bpr %u (%s)", what, info.id,
			    info.plane[plane].width, info.plane[plane].height, plane, info.plane[plane].stride,
			    render_target ? "render target" : "sampled");
		}
	} else if (!render_target && upload_plane(e, d, target, surface, &info, plane, format) == 0) {
		forget_import(e, (GLuint)bound);
		e->stats.surfaces_uploaded++;
		error = 0;
		if (info.plane[plane].width >= 512 || e->surface_reports < B2L_EAGL_REPORTS) {
			e->surface_reports++;
			b2l_drm_logf("eagl: %s surface %u %ux%u plane %u bpr %u (uploaded)", what, info.id,
			    info.plane[plane].width, info.plane[plane].height, plane, info.plane[plane].stride);
		}
	}
	if (error == 0) {
		log_surface_content(e, surface, &info, plane, what);
	}
out:
	if (error != 0) {
		e->stats.surfaces_refused++;
		if ((plane < B2L_EAGL_MAX_PLANES && info.plane[plane].width >= 512) ||
		    e->surface_reports < B2L_EAGL_REPORTS) {
			e->surface_reports++;
			b2l_drm_logf("eagl: %s refused (%d): surface %u format 0x%x plane %u of %u, %ux%u, %u bytes per row",
			    what, error, info.id, info.pixel_format, plane, info.plane_count,
			    plane < B2L_EAGL_MAX_PLANES ? info.plane[plane].width : 0,
			    plane < B2L_EAGL_MAX_PLANES ? info.plane[plane].height : 0,
			    plane < B2L_EAGL_MAX_PLANES ? info.plane[plane].stride : 0);
		}
	}
	leave(e, d, what);
	return error;
}

int
b2l_eagl_attach_image(struct b2l_eagl *e, unsigned target, void *surface, int inverted)
{
	(void)inverted;         /* Core Animation passes 0: rows are in memory order */
	return surface_texture(e, target, surface, 0, true, "attachImage");
}

int
b2l_eagl_tex_image_surface(struct b2l_eagl *e, void *surface, unsigned target, unsigned internal_format,
    unsigned width, unsigned height, unsigned format, unsigned type, unsigned plane, int invert)
{
	(void)internal_format; (void)width; (void)height; (void)format; (void)type; (void)invert;
	return surface_texture(e, target, surface, plane, false, "texImageIOSurface");
}

/*
 * Life cycle.
 */
static char *
copy_extensions(struct b2l_eagl *e)
{
	struct _glapi_table *d = b2l_gl_make_current(e->gl);
	const char *all = (const char *)CALL_GetString(d, (GL_EXTENSIONS));
	char *copy = strdup(all != NULL ? all : "");

	if (copy != NULL && (e->options & B2L_EAGL_OPTION_NO_FETCH)) {
		/* Rename it in place: no caller will ask for the new name. */
		char *hit = strstr(copy, "GL_EXT_shader_framebuffer_fetch");

		while (hit != NULL) {
			hit[3] = 'x';
			hit = strstr(hit + 1, "GL_EXT_shader_framebuffer_fetch");
		}
	}
	return copy;
}

struct b2l_eagl *
b2l_eagl_create(uint32_t options, const struct b2l_eagl_surface_ops *ops)
{
	struct b2l_eagl *e = calloc(1, sizeof(*e));

	if (e == NULL) {
		return NULL;
	}
	e->gl = b2l_gl_create(NULL);
	if (e->gl == NULL) {
		free(e);
		return NULL;
	}
	pthread_mutex_init(&e->lock, NULL);
	e->options = options;
	if (ops != NULL) {
		e->surface_ops = *ops;
	}
	e->summary_ns = now_ns();
	e->extensions = copy_extensions(e);
	build_table(e);
	struct _glapi_table *d = b2l_gl_make_current(e->gl);
	b2l_drm_logf("eagl: context on %s, %s, options 0x%x", (const char *)CALL_GetString(d, (GL_RENDERER)),
	    (const char *)CALL_GetString(d, (GL_VERSION)), options);
	if (e->extensions == NULL) {
		b2l_eagl_destroy(e);
		return NULL;
	}
	return e;
}

void
b2l_eagl_destroy(struct b2l_eagl *e)
{
	if (e == NULL) {
		return;
	}
	for (unsigned i = 0; i < B2L_EAGL_MAX_SHADERS; i++) {
		free(e->shaders[i].source);
	}
	b2l_gl_destroy(e->gl);
	free(e->imports);
	free(e->extensions);
	pthread_mutex_destroy(&e->lock);
	free(e);
}

void *
b2l_eagl_macro_context(struct b2l_eagl *e)
{
	return e->macro;
}

unsigned
b2l_eagl_entry_count(void)
{
	return B2L_GLI_COUNT;
}

int
b2l_eagl_entry_index(const char *name)
{
#define B2L_GLI_FIND(index, entry)      if (strcmp(name, #entry) == 0) return index;
	B2L_GLI_ENTRIES(B2L_GLI_FIND)
	return -1;
}

int
b2l_eagl_entry_implemented(unsigned index)
{
#define B2L_GLI_HAVE(i, entry)  if (index == i) return 1;
	B2L_GLI_IMPLEMENTED(B2L_GLI_HAVE)
	return 0;
}

static GLuint
framebuffer_texture(struct b2l_eagl *e, GLuint fbo)
{
	for (unsigned i = 0; fbo != 0 && i < (unsigned)(sizeof(e->targets) / sizeof(e->targets[0])); i++) {
		if (e->targets[i].fbo == fbo) {
			return e->targets[i].texture;
		}
	}
	return 0;
}

/*
 * One completed frame: what it was made of and, with the probe option, what
 * the render target holds at the end of it. Called with the lock held, after
 * the GPU has finished.
 */
static void
frame_diagnostics(struct b2l_eagl *e)
{
	uint64_t frame = ++e->frames;
	GLuint texture = framebuffer_texture(e, e->draw_fbo);
	struct b2l_eagl_import *target = import_for(e, texture);
	uint32_t surface = target != NULL ? target->surface : 0;

	if (frame <= 12 || frame % 20 == 0) {
		char sampled[96] = "";
		int at = 0;

		for (unsigned i = 0; i < e->frame_sampled_count && (size_t)at < sizeof(sampled); i++) {
			struct b2l_eagl_import *import = NULL;
			int n;

			for (unsigned j = 0; j < e->import_count; j++) {
				if (e->imports[j].surface == e->frame_sampled_surfaces[i]) {
					import = &e->imports[j];
					break;
				}
			}
			n = snprintf(sampled + at, sizeof(sampled) - (size_t)at, " %u(%ux%u)",
			    e->frame_sampled_surfaces[i], import != NULL ? import->width : 0,
			    import != NULL ? import->height : 0);
			if (n < 0) {
				break;
			}
			at += n;
		}
		char targets[96] = "";
		int sat = 0;

		for (unsigned i = 0; i < e->frame_target_count && (size_t)sat < sizeof(targets); i++) {
			int n = snprintf(targets + sat, sizeof(targets) - (size_t)sat, " %u:%u:%llu",
			    e->frame_targets[i].fbo, e->frame_targets[i].surface,
			    (unsigned long long)e->frame_targets[i].draws);
			if (n < 0) {
				break;
			}
			sat += n;
		}
		b2l_drm_logf("eagl: frame %llu fbo %u texture %u surface %u viewport %d,%d %dx%d "
		    "draws %llu verts %llu clears %llu whole %llu textures %llu scissors %llu "
		    "sampled %llu [%s ] targets [%s ]",
		    (unsigned long long)frame, e->draw_fbo, texture, surface,
		    e->viewport[0], e->viewport[1], e->viewport[2], e->viewport[3],
		    (unsigned long long)e->frame_draws, (unsigned long long)e->frame_vertices,
		    (unsigned long long)e->frame_clears, (unsigned long long)e->frame_full_clears,
		    (unsigned long long)e->frame_textures, (unsigned long long)e->frame_scissors,
		    (unsigned long long)e->frame_sampled_draws, sampled, targets);
	}
	/* The probe reads what the frame left in the memory of every whole-screen
	 * render target, straight from the surface mapping. That is the same
	 * memory the kernel copies to the panel, so a black sample here with a
	 * black shot means the renderer drew nothing; content here with a black
	 * shot means the copy or the presented buffer is at fault. */
	if ((e->options & B2L_EAGL_OPTION_PROBE) != 0 && e->probes < 160 && frame % 8 == 0) {
		char parts[192] = "";
		int at = 0;
		unsigned probed = 0;

		for (unsigned i = 0; i < e->import_count && probed < 4; i++) {
			struct b2l_eagl_import *import = &e->imports[i];
			unsigned nonblack = 0, brightest = 0;
			int n;

			if (!import->render_target || import->width < 512 || import->reference == NULL) {
				continue;
			}
			if (!sample_plane(e, import->reference, import->width, import->height, import->stride,
			    import->offset, &nonblack, &brightest)) {
				continue;
			}
			probed++;
			n = snprintf(parts + at, sizeof(parts) - (size_t)at, " %u=%u/64,%u",
			    import->surface, nonblack, brightest);
			if (n < 0) {
				break;
			}
			at += n;
			if ((size_t)at >= sizeof(parts)) {
				break;
			}
		}
		if (probed > 0) {
			e->probes++;
			b2l_drm_logf("eagl: probe frame %llu fbo %u [%s ]", (unsigned long long)frame,
			    e->draw_fbo, parts);
		}
	}
	e->frame_draws = e->frame_vertices = e->frame_clears = 0;
	e->frame_full_clears = e->frame_textures = e->frame_scissors = 0;
	e->frame_sampled_draws = 0;
	e->frame_sampled_count = 0;
	e->frame_target_count = 0;
}

void
b2l_eagl_finish(struct b2l_eagl *e)
{
	pthread_mutex_lock(&e->lock);
	e->stats.flushes++;
	b2l_gl_finish(e->gl);
	b2l_gl_make_current(e->gl);
	frame_diagnostics(e);
	pthread_mutex_unlock(&e->lock);
}

void
b2l_eagl_get_stats(struct b2l_eagl *e, struct b2l_eagl_stats *stats)
{
	pthread_mutex_lock(&e->lock);
	*stats = e->stats;
	stats->surface_textures = e->import_count;
	pthread_mutex_unlock(&e->lock);
}
