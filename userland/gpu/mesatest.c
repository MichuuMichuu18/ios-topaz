#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OSMESA_RGBA                  0x1908
#define OSMESA_FORMAT                0x22
#define OSMESA_DEPTH_BITS            0x30
#define OSMESA_STENCIL_BITS          0x31
#define OSMESA_PROFILE               0x33
#define OSMESA_CONTEXT_MAJOR_VERSION 0x36
#define OSMESA_CONTEXT_MINOR_VERSION 0x37
#define OSMESA_ES_PROFILE            0x38

#define GL_UNSIGNED_BYTE             0x1401u
#define GL_RGBA                      0x1908u
#define GL_TEXTURE_2D                0x0de1u
#define GL_VENDOR                    0x1f00u
#define GL_RENDERER                  0x1f01u
#define GL_VERSION                   0x1f02u
#define GL_COLOR_BUFFER_BIT          0x00004000u
#define GL_FRAMEBUFFER               0x8d40u
#define GL_COLOR_ATTACHMENT0         0x8ce0u
#define GL_FRAMEBUFFER_COMPLETE      0x8cd5u

#define FB_W 64
#define FB_H 64

typedef struct osmesa_context *OSMesaContext;
typedef OSMesaContext (*pfn_OSMesaCreateContextAttribs)(const int *, OSMesaContext);
typedef unsigned char (*pfn_OSMesaMakeCurrent)(OSMesaContext, void *, unsigned, int, int);
typedef void (*pfn_OSMesaDestroyContext)(OSMesaContext);
typedef void (*(*pfn_OSMesaGetProcAddress)(const char *))(void);

typedef const unsigned char *(*pfn_glGetString)(unsigned);
typedef unsigned (*pfn_glGetError)(void);
typedef void (*pfn_glViewport)(int, int, int, int);
typedef void (*pfn_glClearColor)(float, float, float, float);
typedef void (*pfn_glClear)(unsigned);
typedef void (*pfn_glFinish)(void);
typedef void (*pfn_glReadPixels)(int, int, int, int, unsigned, unsigned, void *);
typedef void (*pfn_glGenTextures)(int, unsigned *);
typedef void (*pfn_glBindTexture)(unsigned, unsigned);
typedef void (*pfn_glDeleteTextures)(int, const unsigned *);
typedef void (*pfn_glGenFramebuffers)(int, unsigned *);
typedef void (*pfn_glBindFramebuffer)(unsigned, unsigned);
typedef void (*pfn_glFramebufferTexture2D)(unsigned, unsigned, unsigned, unsigned, int);
typedef unsigned (*pfn_glCheckFramebufferStatus)(unsigned);
typedef void (*pfn_glDeleteFramebuffers)(int, const unsigned *);
typedef void (*pfn_glEGLImageTargetTexture2DOES)(unsigned, void *);

static void *
load_sym(void *lib, pfn_OSMesaGetProcAddress gpa, const char *name)
{
	void *p = gpa ? (void *)gpa(name) : NULL;
	if (p == NULL) {
		p = dlsym(lib, name);
	}
	return p;
}

#define LOAD_REQ(dst, lib, gpa, name) do { \
	void *_sym = load_sym((lib), (gpa), (name)); \
	if (_sym == NULL) { \
		printf("mesatest: missing symbol %s\n", (name)); \
		dlclose(lib); \
		return 1; \
	} \
	memcpy(&(dst), &_sym, sizeof(dst)); \
} while (0)

int
main(int argc, char **argv)
{
	const char *lib_path = getenv("MESA_LIB");
	if (lib_path == NULL || lib_path[0] == '\0') {
		lib_path = "/topaz/lib/libOSMesa.8.dylib";
	}
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--software") == 0) {
			setenv("OSMESA_SOFTWARE", "1", 1);
		} else if (strcmp(argv[i], "--lib") == 0 && i + 1 < argc) {
			lib_path = argv[++i];
		}
	}

	printf("mesatest: dlopen %s\n", lib_path);
	fflush(stdout);
	void *lib = dlopen(lib_path, RTLD_NOW | RTLD_GLOBAL);
	if (lib == NULL) {
		printf("mesatest: dlopen failed: %s\n", dlerror());
		return 1;
	}

	pfn_OSMesaCreateContextAttribs create_ctx = NULL;
	pfn_OSMesaMakeCurrent make_current = NULL;
	pfn_OSMesaDestroyContext destroy_ctx = NULL;
	pfn_OSMesaGetProcAddress gpa = NULL;
	LOAD_REQ(create_ctx, lib, NULL, "OSMesaCreateContextAttribs");
	LOAD_REQ(make_current, lib, NULL, "OSMesaMakeCurrent");
	LOAD_REQ(destroy_ctx, lib, NULL, "OSMesaDestroyContext");
	LOAD_REQ(gpa, lib, NULL, "OSMesaGetProcAddress");

	int major = 3;
	const int attrs3[] = {
		OSMESA_FORMAT, OSMESA_RGBA,
		OSMESA_DEPTH_BITS, 24,
		OSMESA_STENCIL_BITS, 8,
		OSMESA_PROFILE, OSMESA_ES_PROFILE,
		OSMESA_CONTEXT_MAJOR_VERSION, 3,
		OSMESA_CONTEXT_MINOR_VERSION, 0,
		0
	};
	OSMesaContext ctx = create_ctx(attrs3, NULL);
	if (ctx == NULL) {
		major = 2;
		const int attrs2[] = {
			OSMESA_FORMAT, OSMESA_RGBA,
			OSMESA_DEPTH_BITS, 24,
			OSMESA_STENCIL_BITS, 8,
			OSMESA_PROFILE, OSMESA_ES_PROFILE,
			OSMESA_CONTEXT_MAJOR_VERSION, 2,
			OSMESA_CONTEXT_MINOR_VERSION, 0,
			0
		};
		ctx = create_ctx(attrs2, NULL);
	}
	if (ctx == NULL) {
		printf("mesatest: OSMesaCreateContextAttribs failed\n");
		dlclose(lib);
		return 1;
	}

	size_t buf_sz = FB_W * FB_H * 4u;
	unsigned char *buf = (unsigned char *)malloc(buf_sz);
	if (buf == NULL) {
		printf("mesatest: malloc failed\n");
		destroy_ctx(ctx);
		dlclose(lib);
		return 1;
	}
	memset(buf, 0xaa, buf_sz);

	if (!make_current(ctx, buf, GL_UNSIGNED_BYTE, FB_W, FB_H)) {
		printf("mesatest: OSMesaMakeCurrent failed\n");
		free(buf);
		destroy_ctx(ctx);
		dlclose(lib);
		return 1;
	}

	pfn_glGetString gl_get_string = NULL;
	pfn_glGetError gl_get_error = NULL;
	pfn_glViewport gl_viewport = NULL;
	pfn_glClearColor gl_clear_color = NULL;
	pfn_glClear gl_clear = NULL;
	pfn_glFinish gl_finish = NULL;
	pfn_glReadPixels gl_read_pixels = NULL;
	LOAD_REQ(gl_get_string, lib, gpa, "glGetString");
	LOAD_REQ(gl_get_error, lib, gpa, "glGetError");
	LOAD_REQ(gl_viewport, lib, gpa, "glViewport");
	LOAD_REQ(gl_clear_color, lib, gpa, "glClearColor");
	LOAD_REQ(gl_clear, lib, gpa, "glClear");
	LOAD_REQ(gl_finish, lib, gpa, "glFinish");
	LOAD_REQ(gl_read_pixels, lib, gpa, "glReadPixels");

	const char *vendor = (const char *)gl_get_string(GL_VENDOR);
	const char *renderer = (const char *)gl_get_string(GL_RENDERER);
	const char *version = (const char *)gl_get_string(GL_VERSION);
	printf("mesatest: es=%d vendor=\"%s\" renderer=\"%s\" version=\"%s\"\n",
	    major, vendor ? vendor : "(null)",
	    renderer ? renderer : "(null)", version ? version : "(null)");
	fflush(stdout);

	while (gl_get_error() != 0) {
	}

	gl_viewport(0, 0, FB_W, FB_H);
	gl_clear_color(0.25f, 0.50f, 0.75f, 1.0f);
	gl_clear(GL_COLOR_BUFFER_BIT);
	gl_finish();

	unsigned char px[4] = { 0, 0, 0, 0 };
	gl_read_pixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	unsigned err = gl_get_error();
	int clear_ok = (err == 0 &&
	    abs((int)px[0] - 64) <= 2 &&
	    abs((int)px[1] - 128) <= 2 &&
	    abs((int)px[2] - 191) <= 2 &&
	    abs((int)px[3] - 255) <= 2);
	printf("mesatest: clear err=0x%x readpx=(%u,%u,%u,%u) buf0=(%u,%u,%u,%u) %s\n",
	    err, px[0], px[1], px[2], px[3], buf[0], buf[1], buf[2], buf[3],
	    clear_ok ? "PASS" : "FAIL");
	fflush(stdout);

	int is_sw = (renderer == NULL ||
	    strstr(renderer, "softpipe") != NULL ||
	    strstr(renderer, "llvmpipe") != NULL);
	if (is_sw) {
		printf("mesatest: surface_import SKIP (software renderer)\n");
	} else {
		pfn_glEGLImageTargetTexture2DOES img_target = NULL;
		pfn_glGenTextures gl_gen_textures = NULL;
		pfn_glBindTexture gl_bind_texture = NULL;
		pfn_glDeleteTextures gl_delete_textures = NULL;
		pfn_glGenFramebuffers gl_gen_fbs = NULL;
		pfn_glBindFramebuffer gl_bind_fb = NULL;
		pfn_glFramebufferTexture2D gl_fb_tex2d = NULL;
		pfn_glCheckFramebufferStatus gl_check_fb = NULL;
		pfn_glDeleteFramebuffers gl_delete_fbs = NULL;

		void *sym = load_sym(lib, gpa, "glEGLImageTargetTexture2DOES");
		memcpy(&img_target, &sym, sizeof(img_target));
		if (img_target == NULL) {
			printf("mesatest: surface_import SKIP (no glEGLImageTargetTexture2DOES)\n");
		} else {
			LOAD_REQ(gl_gen_textures, lib, gpa, "glGenTextures");
			LOAD_REQ(gl_bind_texture, lib, gpa, "glBindTexture");
			LOAD_REQ(gl_delete_textures, lib, gpa, "glDeleteTextures");
			LOAD_REQ(gl_gen_fbs, lib, gpa, "glGenFramebuffers");
			LOAD_REQ(gl_bind_fb, lib, gpa, "glBindFramebuffer");
			LOAD_REQ(gl_fb_tex2d, lib, gpa, "glFramebufferTexture2D");
			LOAD_REQ(gl_check_fb, lib, gpa, "glCheckFramebufferStatus");
			LOAD_REQ(gl_delete_fbs, lib, gpa, "glDeleteFramebuffers");

			while (gl_get_error() != 0) {
			}
			unsigned tex = 0, fb = 0;
			gl_gen_textures(1, &tex);
			gl_bind_texture(GL_TEXTURE_2D, tex);
			img_target(GL_TEXTURE_2D, (void *)(uintptr_t)1u);
			unsigned ierr = gl_get_error();
			if (ierr != 0) {
				printf("mesatest: surface_import(1) bind FAIL err=0x%x\n", ierr);
			} else {
				gl_gen_fbs(1, &fb);
				gl_bind_fb(GL_FRAMEBUFFER, fb);
				gl_fb_tex2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
				unsigned st = gl_check_fb(GL_FRAMEBUFFER);
				unsigned char spx[4] = { 0, 0, 0, 0 };
				unsigned rerr = 0;
				if (st == GL_FRAMEBUFFER_COMPLETE) {
					gl_read_pixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, spx);
					rerr = gl_get_error();
				}
				printf("mesatest: surface_import(1) fbo=0x%x readerr=0x%x px=(%u,%u,%u,%u) %s\n",
				    st, rerr, spx[0], spx[1], spx[2], spx[3],
				    (st == GL_FRAMEBUFFER_COMPLETE && rerr == 0) ? "PASS" : "FAIL");
				gl_bind_fb(GL_FRAMEBUFFER, 0);
				gl_delete_fbs(1, &fb);
			}
			gl_bind_texture(GL_TEXTURE_2D, 0);
			gl_delete_textures(1, &tex);
		}
	}

	make_current(NULL, NULL, 0, 0, 0);
	destroy_ctx(ctx);
	free(buf);
	dlclose(lib);
	printf("mesatest: %s\n", clear_ok ? "PASS" : "FAIL");
	return clear_ok ? 0 : 1;
}
