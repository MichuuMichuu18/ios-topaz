#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>

#include <ctype.h>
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

#define RGPU_SEL_SURFACE             0x7eu
#define RGPU_SURFACE_DESCRIBE        0xffffffffu
#define PIXFMT_BGRA                  0x42475241u

#define FB_W 64
#define FB_H 64
#define SURF_W 128
#define SURF_H 128
#define SURF_BPR 512

struct rgpu_surface_req {
	uint32_t surface;
	uint32_t handle;
	uint64_t size;
	uint32_t offset;
	uint32_t row_bytes;
	uint32_t width;
	uint32_t height;
	uint32_t pixel_format;
	uint32_t planes;
};
_Static_assert(sizeof(struct rgpu_surface_req) == 40, "rgpu_surface_req size");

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

static void
fmt_fourcc(uint32_t f, char out[5])
{
	for (int i = 0; i < 4; i++) {
		unsigned char c = (unsigned char)((f >> (24 - i * 8)) & 0xffu);
		out[i] = isprint(c) ? (char)c : '?';
	}
	out[4] = '\0';
}

static void
rgpu_probe_surface(uint32_t sid, uint32_t *w_out, uint32_t *h_out)
{
	io_service_t svc = IOServiceGetMatchingService(
	    kIOMainPortDefault, IOServiceMatching("RedwoodGPU"));
	if (svc == MACH_PORT_NULL) {
		printf("mesatest: rgpu_probe(%u) RedwoodGPU service not found\n", sid);
		fflush(stdout);
		return;
	}
	io_connect_t conn = MACH_PORT_NULL;
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
	IOObjectRelease(svc);
	if (kr != KERN_SUCCESS || conn == MACH_PORT_NULL) {
		printf("mesatest: rgpu_probe(%u) IOServiceOpen failed kr=0x%x\n", sid, kr);
		fflush(stdout);
		return;
	}

	struct rgpu_surface_req req;
	size_t out_sz = sizeof(req);
	memset(&req, 0, sizeof(req));
	req.surface = sid;
	req.handle = RGPU_SURFACE_DESCRIBE;
	kr = IOConnectCallStructMethod(conn, RGPU_SEL_SURFACE, &req, sizeof(req), &req, &out_sz);
	char cc[5];
	fmt_fourcc(req.pixel_format, cc);
	printf("mesatest: rgpu_probe(%u) describe kr=0x%x %ux%u bpr=%u off=%u size=0x%llx fmt=0x%08x('%s') planes=%u\n",
	    sid, kr, req.width, req.height, req.row_bytes, req.offset,
	    (unsigned long long)req.size, req.pixel_format, cc, req.planes);
	if (kr == KERN_SUCCESS && w_out && h_out) {
		*w_out = req.width;
		*h_out = req.height;
	}

	memset(&req, 0, sizeof(req));
	req.surface = sid;
	req.handle = 0;
	out_sz = sizeof(req);
	kr = IOConnectCallStructMethod(conn, RGPU_SEL_SURFACE, &req, sizeof(req), &req, &out_sz);
	printf("mesatest: rgpu_probe(%u) import kr=0x%x handle=%u\n", sid, kr, req.handle);
	fflush(stdout);

	IOServiceClose(conn);
}

static IOSurfaceRef
create_aligned_bgra_surface(int32_t w, int32_t h, int32_t bpr)
{
	int32_t bpe = 4;
	int32_t pf = (int32_t)PIXFMT_BGRA;
	CFMutableDictionaryRef d = CFDictionaryCreateMutable(
	    kCFAllocatorDefault, 5, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (!d) {
		return NULL;
	}
	CFNumberRef nw = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &w);
	CFNumberRef nh = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &h);
	CFNumberRef nbpe = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &bpe);
	CFNumberRef nbpr = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &bpr);
	CFNumberRef npf = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pf);
	CFDictionarySetValue(d, kIOSurfaceWidth, nw);
	CFDictionarySetValue(d, kIOSurfaceHeight, nh);
	CFDictionarySetValue(d, kIOSurfaceBytesPerElement, nbpe);
	CFDictionarySetValue(d, kIOSurfaceBytesPerRow, nbpr);
	CFDictionarySetValue(d, kIOSurfacePixelFormat, npf);
	IOSurfaceRef surf = IOSurfaceCreate(d);
	CFRelease(npf);
	CFRelease(nbpr);
	CFRelease(nbpe);
	CFRelease(nh);
	CFRelease(nw);
	CFRelease(d);
	return surf;
}

static int
test_surface(const char *tag, uint32_t sid, IOSurfaceRef backing,
    pfn_glEGLImageTargetTexture2DOES img_target,
    pfn_glGenTextures gl_gen_textures, pfn_glBindTexture gl_bind_texture,
    pfn_glDeleteTextures gl_delete_textures, pfn_glGenFramebuffers gl_gen_fbs,
    pfn_glBindFramebuffer gl_bind_fb, pfn_glFramebufferTexture2D gl_fb_tex2d,
    pfn_glCheckFramebufferStatus gl_check_fb, pfn_glDeleteFramebuffers gl_delete_fbs,
    pfn_glViewport gl_viewport, pfn_glClearColor gl_clear_color, pfn_glClear gl_clear,
    pfn_glFinish gl_finish, pfn_glReadPixels gl_read_pixels, pfn_glGetError gl_get_error)
{
	uint32_t sw = 0, sh = 0;
	rgpu_probe_surface(sid, &sw, &sh);

	while (gl_get_error() != 0) {
	}
	unsigned tex = 0, fb = 0;
	gl_gen_textures(1, &tex);
	gl_bind_texture(GL_TEXTURE_2D, tex);
	img_target(GL_TEXTURE_2D, (void *)(uintptr_t)sid);
	unsigned ierr = gl_get_error();
	if (ierr != 0) {
		printf("mesatest: surface_import(%s:%u) bind FAIL err=0x%x\n", tag, sid, ierr);
		fflush(stdout);
		gl_bind_texture(GL_TEXTURE_2D, 0);
		gl_delete_textures(1, &tex);
		return 0;
	}

	gl_gen_fbs(1, &fb);
	gl_bind_fb(GL_FRAMEBUFFER, fb);
	gl_fb_tex2d(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
	unsigned ferr = gl_get_error();
	unsigned st = gl_check_fb(GL_FRAMEBUFFER);
	unsigned char spx[4] = { 0, 0, 0, 0 };
	unsigned rerr = 0;
	int ok = 0;
	int cpu_ok = -1;

	if (st == GL_FRAMEBUFFER_COMPLETE) {
		if (backing != NULL && sw > 0 && sh > 0) {
			gl_viewport(0, 0, (int)sw, (int)sh);
			gl_clear_color(0.25f, 0.50f, 0.75f, 1.0f);
			gl_clear(GL_COLOR_BUFFER_BIT);
			gl_finish();
		}
		gl_read_pixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, spx);
		rerr = gl_get_error();
		ok = (ferr == 0 && rerr == 0);
		if (backing != NULL) {
			ok = ok &&
			    abs((int)spx[0] - 64) <= 2 &&
			    abs((int)spx[1] - 128) <= 2 &&
			    abs((int)spx[2] - 191) <= 2 &&
			    abs((int)spx[3] - 255) <= 2;
			uint32_t seed = 0;
			if (IOSurfaceLock(backing, kIOSurfaceLockReadOnly, &seed) == KERN_SUCCESS) {
				const unsigned char *p = (const unsigned char *)IOSurfaceGetBaseAddress(backing);
				if (p != NULL) {
					cpu_ok = (abs((int)p[0] - 191) <= 2 &&
					          abs((int)p[1] - 128) <= 2 &&
					          abs((int)p[2] - 64) <= 2 &&
					          abs((int)p[3] - 255) <= 2);
					printf("mesatest: surface_import(%s:%u) cpu_bgra=(%u,%u,%u,%u) %s\n",
					    tag, sid, p[0], p[1], p[2], p[3], cpu_ok ? "PASS" : "FAIL");
				}
				IOSurfaceUnlock(backing, kIOSurfaceLockReadOnly, &seed);
			}
			ok = ok && (cpu_ok == 1);
		}
	}

	printf("mesatest: surface_import(%s:%u) fberr=0x%x fbo=0x%x readerr=0x%x px=(%u,%u,%u,%u) %s\n",
	    tag, sid, ferr, st, rerr, spx[0], spx[1], spx[2], spx[3], ok ? "PASS" : "FAIL");
	fflush(stdout);

	gl_bind_fb(GL_FRAMEBUFFER, 0);
	gl_delete_fbs(1, &fb);
	gl_bind_texture(GL_TEXTURE_2D, 0);
	gl_delete_textures(1, &tex);
	gl_viewport(0, 0, FB_W, FB_H);
	return ok;
}

int
main(int argc, char **argv)
{
	const char *lib_path = getenv("MESA_LIB");
	uint32_t extra_sid = 0;
	if (lib_path == NULL || lib_path[0] == '\0') {
		lib_path = "/topaz/lib/libOSMesa.8.dylib";
	}
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--software") == 0) {
			setenv("OSMESA_SOFTWARE", "1", 1);
		} else if (strcmp(argv[i], "--lib") == 0 && i + 1 < argc) {
			lib_path = argv[++i];
		} else if (strcmp(argv[i], "--surface") == 0 && i + 1 < argc) {
			extra_sid = (uint32_t)strtoul(argv[++i], NULL, 0);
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

	int aligned_ok = 1;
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

			/* Scanout surface(1) is informational (32B-aligned stride 4320). */
			(void)test_surface("fb", 1u, NULL, img_target,
			    gl_gen_textures, gl_bind_texture, gl_delete_textures,
			    gl_gen_fbs, gl_bind_fb, gl_fb_tex2d, gl_check_fb, gl_delete_fbs,
			    gl_viewport, gl_clear_color, gl_clear, gl_finish, gl_read_pixels, gl_get_error);

			if (extra_sid != 0u) {
				(void)test_surface("arg", extra_sid, NULL, img_target,
				    gl_gen_textures, gl_bind_texture, gl_delete_textures,
				    gl_gen_fbs, gl_bind_fb, gl_fb_tex2d, gl_check_fb, gl_delete_fbs,
				    gl_viewport, gl_clear_color, gl_clear, gl_finish, gl_read_pixels, gl_get_error);
			}

			IOSurfaceRef aligned = create_aligned_bgra_surface(SURF_W, SURF_H, SURF_BPR);
			if (aligned == NULL) {
				printf("mesatest: IOSurfaceCreate(%dx%d bpr=%d) FAIL\n", SURF_W, SURF_H, SURF_BPR);
				aligned_ok = 0;
			} else {
				uint32_t sid = IOSurfaceGetID(aligned);
				aligned_ok = test_surface("aligned", sid, aligned, img_target,
				    gl_gen_textures, gl_bind_texture, gl_delete_textures,
				    gl_gen_fbs, gl_bind_fb, gl_fb_tex2d, gl_check_fb, gl_delete_fbs,
				    gl_viewport, gl_clear_color, gl_clear, gl_finish, gl_read_pixels, gl_get_error);
				CFRelease(aligned);
			}
		}
	}

	make_current(NULL, NULL, 0, 0, 0);
	destroy_ctx(ctx);
	free(buf);
	dlclose(lib);
	int overall = clear_ok && aligned_ok;
	printf("mesatest: %s\n", overall ? "PASS" : "FAIL");
	return overall ? 0 : 1;
}
