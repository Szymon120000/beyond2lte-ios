/* SPDX-License-Identifier: BSD-2-Clause
 * A short check of the EAGL layer, made the way Core Animation uses it:
 * every call goes through the macro context's table, shaders are built with
 * the ARB entries, vertices and indices come from client memory, and the
 * target is a texture on a framebuffer object.
 *
 * On the phone it runs once before the window server is given the context
 * (b2l_ca_hook.c) and compares what the GPU drew with what it should have
 * drawn. On the build machine the stand-in kernel runs no jobs, so only the
 * calls themselves are checked: shaders compile and link, the framebuffer is
 * complete, no GL error is raised, and the jobs reach the kernel.
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "util/glheader.h"

#include "b2l_drm.h"
#include "b2l_eagl.h"

#ifndef GL_BGRA_EXT
#define GL_BGRA_EXT 0x80E1
#endif
#define SIZE            64
#define TOLERANCE       3

/* The shape of Core Animation's simplest shader pair: one texture modulated
 * by a vertex colour. */
static const char vertex_source[] =
    "uniform highp mat4 vertex_matrix;\n"
    "attribute highp vec4 vertex_position;\n"
    "attribute lowp vec4 vertex_color;\n"
    "attribute highp vec2 vertex_texcoord0;\n"
    "varying lowp vec4 color;\n"
    "varying highp vec2 texcoord0_0;\n"
    "void main() {\n"
    "  gl_Position = vertex_matrix * vertex_position;\n"
    "  color = vertex_color;\n"
    "  texcoord0_0 = vertex_texcoord0;\n"
    "}\n";
static const char fragment_source[] =
    "uniform lowp sampler2D texture0;\n"
    "varying lowp vec4 color;\n"
    "varying highp vec2 texcoord0_0;\n"
    "void main() {\n"
    "  lowp vec4 s0 = texture2D(texture0, texcoord0_0);\n"
    "  gl_FragData[0] = s0 * color;\n"
    "}\n";

struct vertex {
	float position[4];
	float texcoord[2];
	uint8_t color[4];
};

struct calls {
	struct b2l_eagl *eagl;
	void **table;           /* the macro context: [0] is the first argument */
};

/* A table entry by name, cast to its type by the caller. */
static void *
entry(const struct calls *c, const char *name)
{
	int index = b2l_eagl_entry_index(name);

	return index < 0 ? NULL : c->table[1 + index];
}

#define CALL(c, name, type, ...)        (((type)entry(c, name))((c)->table[0], ##__VA_ARGS__))

typedef void (*fn_v)(void *);
typedef void (*fn_e)(void *, GLenum);
typedef void (*fn_ee)(void *, GLenum, GLenum);
typedef void (*fn_eu)(void *, GLenum, GLuint);
typedef void (*fn_u)(void *, GLuint);
typedef void (*fn_gen)(void *, GLsizei, GLuint *);
typedef void (*fn_del)(void *, GLsizei, const GLuint *);
typedef void (*fn_eei)(void *, GLenum, GLenum, GLint);
typedef void (*fn_teximage)(void *, GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
typedef void (*fn_fbtex)(void *, GLenum, GLenum, GLenum, GLuint, GLint);
typedef GLenum (*fn_status)(void *, GLenum);
typedef GLenum (*fn_error)(void *);
typedef void (*fn_4i)(void *, GLint, GLint, GLsizei, GLsizei);
typedef void (*fn_4f)(void *, GLfloat, GLfloat, GLfloat, GLfloat);
typedef void *(*fn_create_shader)(void *, GLenum);
typedef void *(*fn_create_program)(void *);
typedef void (*fn_source)(void *, void *, GLsizei, const char *const *, const GLint *);
typedef void (*fn_h)(void *, void *);
typedef void (*fn_hh)(void *, void *, void *);
typedef void (*fn_bind_attrib)(void *, void *, GLuint, const char *);
typedef GLint (*fn_location)(void *, void *, const char *);
typedef void (*fn_param)(void *, void *, GLenum, GLint *);
typedef void (*fn_1i)(void *, GLint, GLint);
typedef void (*fn_matrix)(void *, GLint, GLsizei, GLboolean, const GLfloat *);
typedef void (*fn_attrib)(void *, GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
typedef void (*fn_draw)(void *, GLenum, GLsizei, GLenum, const void *);
typedef void (*fn_read)(void *, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
typedef void (*fn_pixel_store)(void *, GLenum, GLint);

static bool
near(const uint8_t *pixel, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
	const uint8_t want[4] = { r, g, b, a };

	for (unsigned i = 0; i < 4; i++) {
		int difference = (int)pixel[i] - (int)want[i];

		if (difference > TOLERANCE || difference < -TOLERANCE) {
			return false;
		}
	}
	return true;
}

static void
quad(const struct calls *c, float x0, float y0, float x1, float y1, uint8_t alpha)
{
	static const uint16_t indices[6] = { 0, 1, 2, 2, 3, 0 };        /* as Core Animation's quads */
	const struct vertex vertices[4] = {
		{ { x0, y0, 0, 1 }, { 0, 0 }, { 255, 255, 255, alpha } },
		{ { x1, y0, 0, 1 }, { 1, 0 }, { 255, 255, 255, alpha } },
		{ { x1, y1, 0, 1 }, { 1, 1 }, { 255, 255, 255, alpha } },
		{ { x0, y1, 0, 1 }, { 0, 1 }, { 255, 255, 255, alpha } },
	};

	CALL(c, "vertex_attrib_pointer_ARB", fn_attrib, 0, 4, GL_FLOAT, GL_FALSE, (GLsizei)sizeof(struct vertex),
	    vertices[0].position);
	CALL(c, "vertex_attrib_pointer_ARB", fn_attrib, 1, 4, GL_UNSIGNED_BYTE, GL_TRUE, (GLsizei)sizeof(struct vertex),
	    vertices[0].color);
	CALL(c, "vertex_attrib_pointer_ARB", fn_attrib, 2, 2, GL_FLOAT, GL_FALSE, (GLsizei)sizeof(struct vertex),
	    vertices[0].texcoord);
	CALL(c, "draw_elements", fn_draw, GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, indices);
	/* The arrays are on this stack: the draw must have read them by now.
	 * Mesa copies client arrays at the draw call. */
}

int
b2l_eagl_selftest(struct b2l_eagl *eagl)
{
	static const GLfloat identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	static uint8_t source[SIZE * SIZE * 4], result[SIZE * SIZE * 4];
	const struct calls calls = { eagl, b2l_eagl_macro_context(eagl) }, *c = &calls;
	const char *text;
	GLuint textures[2] = { 0, 0 }, framebuffer = 0;
	GLint status = 0, sampler, matrix;
	void *vertex, *fragment, *program;
	int failed = 0;
#if defined(B2L_BACKEND_FAKE)
	const bool pixels = false;      /* no GPU behind the stand-in kernel */
#else
	const bool pixels = true;
#endif

	while (CALL(c, "get_error", fn_error) != GL_NO_ERROR) {
	}
	/* 1: the shaders, through the ARB entries. */
	vertex = CALL(c, "create_shader_object_ARB", fn_create_shader, GL_VERTEX_SHADER);
	fragment = CALL(c, "create_shader_object_ARB", fn_create_shader, GL_FRAGMENT_SHADER);
	program = CALL(c, "create_program_object_ARB", fn_create_program);
	text = vertex_source;
	CALL(c, "shader_source_ARB", fn_source, vertex, 1, &text, NULL);
	CALL(c, "compile_shader_ARB", fn_h, vertex);
	text = fragment_source;
	CALL(c, "shader_source_ARB", fn_source, fragment, 1, &text, NULL);
	CALL(c, "compile_shader_ARB", fn_h, fragment);
	CALL(c, "attach_object_ARB", fn_hh, program, vertex);
	CALL(c, "attach_object_ARB", fn_hh, program, fragment);
	CALL(c, "bind_attrib_location_ARB", fn_bind_attrib, program, 0, "vertex_position");
	CALL(c, "bind_attrib_location_ARB", fn_bind_attrib, program, 1, "vertex_color");
	CALL(c, "bind_attrib_location_ARB", fn_bind_attrib, program, 2, "vertex_texcoord0");
	CALL(c, "link_program_ARB", fn_h, program);
	CALL(c, "get_object_parameteriv_ARB", fn_param, program, GL_LINK_STATUS, &status);
	if (!status) {
		failed = 1;
		goto out;
	}
	CALL(c, "use_program_object_ARB", fn_h, program);
	sampler = CALL(c, "get_uniform_location_ARB", fn_location, program, "texture0");
	matrix = CALL(c, "get_uniform_location_ARB", fn_location, program, "vertex_matrix");
	if (sampler < 0 || matrix < 0) {
		failed = 2;
		goto out;
	}
	CALL(c, "uniform1i_ARB", fn_1i, sampler, 0);
	CALL(c, "uniform_matrix4fv_ARB", fn_matrix, matrix, 1, GL_FALSE, identity);

	/* 2: a source texture uploaded as BGRA into RGBA, as Core Animation
	 * uploads: left half red, right half blue, in BGRA byte order. */
	for (unsigned y = 0; y < SIZE; y++) {
		for (unsigned x = 0; x < SIZE; x++) {
			uint8_t *p = &source[(y * SIZE + x) * 4];

			p[0] = x < SIZE / 2 ? 0 : 255;
			p[1] = 0;
			p[2] = x < SIZE / 2 ? 255 : 0;
			p[3] = 255;
		}
	}
	CALL(c, "gen_textures", fn_gen, 2, textures);
	CALL(c, "active_texture", fn_e, GL_TEXTURE0);
	for (unsigned i = 0; i < 2; i++) {
		CALL(c, "bind_texture", fn_eu, GL_TEXTURE_2D, textures[i]);
		CALL(c, "tex_parameteri", fn_eei, GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		CALL(c, "tex_parameteri", fn_eei, GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		CALL(c, "tex_parameteri", fn_eei, GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		CALL(c, "tex_parameteri", fn_eei, GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		CALL(c, "pixel_storei", fn_pixel_store, GL_UNPACK_ALIGNMENT, 4);
		CALL(c, "tex_image2D", fn_teximage, GL_TEXTURE_2D, 0, GL_RGBA, SIZE, SIZE, 0,
		    i == 0 ? GL_BGRA_EXT : GL_RGBA, GL_UNSIGNED_BYTE, i == 0 ? source : NULL);
	}
	if (CALL(c, "get_error", fn_error) != GL_NO_ERROR) {
		failed = 3;
		goto out;
	}

	/* 3: the second texture as the render target. */
	CALL(c, "gen_framebuffers_EXT", fn_gen, 1, &framebuffer);
	CALL(c, "bind_framebuffer_EXT", fn_eu, GL_FRAMEBUFFER, framebuffer);
	CALL(c, "framebuffer_texture2D_EXT", fn_fbtex, GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[1], 0);
	if (CALL(c, "check_framebuffer_status_EXT", fn_status, GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
		failed = 4;
		goto out;
	}

	/* 4: one frame the way Core Animation builds it: clear to opaque green,
	 * the textured quad over the lower half, then two half-transparent
	 * quads over the upper half, all before anything reads the target. */
	CALL(c, "bind_texture", fn_eu, GL_TEXTURE_2D, textures[0]);
	CALL(c, "viewport", fn_4i, 0, 0, SIZE, SIZE);
	CALL(c, "disable", fn_e, GL_SCISSOR_TEST);
	CALL(c, "disable", fn_e, GL_BLEND);
	CALL(c, "clear_color", fn_4f, 0.0f, 1.0f, 0.0f, 1.0f);
	CALL(c, "clear", fn_e, GL_COLOR_BUFFER_BIT);
	for (GLuint i = 0; i < 3; i++) {
		CALL(c, "enable_vertex_attrib_array_ARB", fn_u, i);
	}
	quad(c, -1, -1, 1, 0, 255);
	CALL(c, "enable", fn_e, GL_BLEND);
	CALL(c, "blend_func", fn_ee, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	quad(c, -1, 0, 0, 1, 128);
	quad(c, 0, 0, 1, 1, 128);
	CALL(c, "disable", fn_e, GL_BLEND);
	CALL(c, "finish", fn_v);
	memset(result, 0x5a, sizeof(result));
	CALL(c, "pixel_storei", fn_pixel_store, GL_PACK_ALIGNMENT, 4);
	CALL(c, "read_pixels", fn_read, 0, 0, SIZE, SIZE, GL_RGBA, GL_UNSIGNED_BYTE, result);
	if (CALL(c, "get_error", fn_error) != GL_NO_ERROR) {
		failed = 5;
		goto out;
	}
	/* The opaque quad: red on the left, blue on the right, either side of
	 * the texture's middle. */
	if (pixels && (!near(&result[(8 * SIZE + 8) * 4], 255, 0, 0, 255) ||
	    !near(&result[(8 * SIZE + 56) * 4], 0, 0, 255, 255) ||
	    !near(&result[(8 * SIZE + 31) * 4], 255, 0, 0, 255) ||
	    !near(&result[(8 * SIZE + 32) * 4], 0, 0, 255, 255))) {
		b2l_drm_logf("eagl: self-test draw: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
		    result[(8 * SIZE + 8) * 4], result[(8 * SIZE + 8) * 4 + 1], result[(8 * SIZE + 8) * 4 + 2],
		    result[(8 * SIZE + 8) * 4 + 3], result[(8 * SIZE + 56) * 4], result[(8 * SIZE + 56) * 4 + 1],
		    result[(8 * SIZE + 56) * 4 + 2], result[(8 * SIZE + 56) * 4 + 3], result[(8 * SIZE + 31) * 4],
		    result[(8 * SIZE + 31) * 4 + 1], result[(8 * SIZE + 31) * 4 + 2], result[(8 * SIZE + 31) * 4 + 3],
		    result[(8 * SIZE + 32) * 4], result[(8 * SIZE + 32) * 4 + 1], result[(8 * SIZE + 32) * 4 + 2],
		    result[(8 * SIZE + 32) * 4 + 3]);
		if (!failed) {
			failed = 6;
		}
	}
	/* The blend quads: texel (255,0,0,255) times colour
	 * (255,255,255,128)/255 is (255,0,0,128); source-over meets the green
	 * the clear and the opaque quad left, (255,127,0). The blue half gives
	 * (0,127,255). Not premultiplied: the filter keeps the colour bytes. */
	if (pixels && (!near(&result[(48 * SIZE + 8) * 4], 255, 127, 0, 255) ||
	    !near(&result[(48 * SIZE + 56) * 4], 0, 127, 255, 255))) {
		b2l_drm_logf("eagl: self-test blend: %02x%02x%02x%02x %02x%02x%02x%02x",
		    result[(48 * SIZE + 8) * 4], result[(48 * SIZE + 8) * 4 + 1], result[(48 * SIZE + 8) * 4 + 2],
		    result[(48 * SIZE + 8) * 4 + 3], result[(48 * SIZE + 56) * 4], result[(48 * SIZE + 56) * 4 + 1],
		    result[(48 * SIZE + 56) * 4 + 2], result[(48 * SIZE + 56) * 4 + 3]);
		if (!failed) {
			failed = 8;
		}
	}

	/* 5: a clear honours the scissor box. Black everywhere, then red only
	 * inside the upper-left quadrant. */
	CALL(c, "disable", fn_e, GL_SCISSOR_TEST);
	CALL(c, "clear_color", fn_4f, 0.0f, 0.0f, 0.0f, 1.0f);
	CALL(c, "clear", fn_e, GL_COLOR_BUFFER_BIT);
	CALL(c, "enable", fn_e, GL_SCISSOR_TEST);
	CALL(c, "scissor", fn_4i, 0, SIZE / 2, SIZE / 2, SIZE / 2);
	CALL(c, "clear_color", fn_4f, 1.0f, 0.0f, 0.0f, 1.0f);
	CALL(c, "clear", fn_e, GL_COLOR_BUFFER_BIT);
	CALL(c, "disable", fn_e, GL_SCISSOR_TEST);
	CALL(c, "finish", fn_v);
	CALL(c, "read_pixels", fn_read, 0, 0, SIZE, SIZE, GL_RGBA, GL_UNSIGNED_BYTE, result);
	if (CALL(c, "get_error", fn_error) != GL_NO_ERROR) {
		failed = 9;
		goto out;
	}
	if (pixels && (!near(&result[(48 * SIZE + 8) * 4], 255, 0, 0, 255) ||          /* inside */
	    !near(&result[(8 * SIZE + 8) * 4], 0, 0, 0, 255) ||                         /* below it */
	    !near(&result[(48 * SIZE + 56) * 4], 0, 0, 0, 255) ||                       /* to its right */
	    !near(&result[(8 * SIZE + 56) * 4], 0, 0, 0, 255))) {
		b2l_drm_logf("eagl: self-test scissor: %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
		    result[(48 * SIZE + 8) * 4], result[(48 * SIZE + 8) * 4 + 1], result[(48 * SIZE + 8) * 4 + 2],
		    result[(48 * SIZE + 8) * 4 + 3], result[(8 * SIZE + 8) * 4], result[(8 * SIZE + 8) * 4 + 1],
		    result[(8 * SIZE + 8) * 4 + 2], result[(8 * SIZE + 8) * 4 + 3], result[(48 * SIZE + 56) * 4],
		    result[(48 * SIZE + 56) * 4 + 1], result[(48 * SIZE + 56) * 4 + 2], result[(48 * SIZE + 56) * 4 + 3],
		    result[(8 * SIZE + 56) * 4], result[(8 * SIZE + 56) * 4 + 1], result[(8 * SIZE + 56) * 4 + 2],
		    result[(8 * SIZE + 56) * 4 + 3]);
		if (!failed) {
			failed = 10;
		}
	}
out:
	/* Leave the context as it was found. */
	for (GLuint i = 0; i < 3; i++) {
		CALL(c, "disable_vertex_attrib_array_ARB", fn_u, i);
	}
	CALL(c, "use_program_object_ARB", fn_h, NULL);
	CALL(c, "bind_framebuffer_EXT", fn_eu, GL_FRAMEBUFFER, 0);
	CALL(c, "bind_texture", fn_eu, GL_TEXTURE_2D, 0);
	if (framebuffer != 0) {
		CALL(c, "delete_framebuffers_EXT", fn_del, 1, &framebuffer);
	}
	if (textures[0] != 0) {
		CALL(c, "delete_textures", fn_del, 2, textures);
	}
	CALL(c, "delete_object_ARB", fn_h, vertex);
	CALL(c, "delete_object_ARB", fn_h, fragment);
	CALL(c, "delete_object_ARB", fn_h, program);
	CALL(c, "finish", fn_v);
	while (CALL(c, "get_error", fn_error) != GL_NO_ERROR) {
	}
	b2l_drm_logf("eagl: self-test %s%s (step %d)", failed ? "FAILED" : "passed", pixels ? "" : ", calls only", failed);
	return failed;
}
