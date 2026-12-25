/*
 * libtopaz-inject.dylib (private build, local only): inserted into backboardd
 * (DYLD_INSERT_LIBRARIES via bbd_wrap). When the kernel has published the
 * GPU service (boot-arg gpu=1, TopazAdreno.cpp), it loads the OpenGL ES library
 * that stands behind EAGLContext, so CoreAnimation's window server draws with
 * the Adreno instead of its software renderer. gl=0 in the boot-args: never.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <errno.h>
#include <mach/mach.h>
#include <objc/runtime.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <syslog.h>
#include <unistd.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define TOPAZ_GL "/topaz/lib/libtopaz-gl.dylib"

/*
 * CoreAnimation's OpenGL ES renderer hands a "function"'s numbers (a colour matrix, ...) to
 * GLContext::function_uniform(); for the functions it has no shader for they go nowhere, and our
 * library draws those with programs of its own (eagl.c) once told them. Without that the lock
 * screen's vibrantColorMatrix layer is a red veil. (Scheme from darwin-redwood inject.c; addresses
 * are this iOS 16.7.16 cache's.)
 */
#define CACHE_BASE              0x180000000UL
#define VT_GLES_CONTEXT         0x1d5b2f6e8UL   /* vtable for CA::OGL::GLESContext */
#define VSLOT(vtable, offset)   ((vtable) + 0x10 + (offset))
#define FN_FUNCTION_SUPPORTED   0x1884b2164UL   /* CA::OGL::GLContext::function_supported() const */
#define FN_FUNCTION_UNIFORM     0x1884b21acUL   /* CA::OGL::GLContext::function_uniform(unsigned, unsigned long, unsigned long, float const*) */

static uintptr_t slide;
static uintptr_t crash_cache_base;
static size_t crash_cache_len;
static uintptr_t crash_inject_base;
static uintptr_t crash_gl_base;
static uintptr_t crash_osmesa_base;

static int
bootarg_has(const char *args, const char *token)
{
	size_t tlen = strlen(token);

	for (const char *p = args; *p != '\0'; ) {
		while (*p == ' ' || *p == '\t') {
			p++;
		}
		if (*p == '\0') {
			break;
		}
		size_t len = strcspn(p, " \t");
		if (len == tlen && memcmp(p, token, tlen) == 0) {
			return 1;
		}
		p += len;
	}
	return 0;
}

static int
replace_virtual(const char *what, uintptr_t slot, uintptr_t expected, void *replacement, void **orig_out)
{
	uintptr_t *entry = (uintptr_t *)(slot + slide);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);
	void *original;

	if (*entry != expected + slide) {
		fprintf(stderr, "topaz-gl: %s: slot holds %#lx, expected %#lx: left alone\n", what, *entry - slide, expected);
		return 0;
	}
	if (vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		fprintf(stderr, "topaz-gl: %s: table not writable\n", what);
		return 0;
	}
	original = (void *)*entry;
	if (orig_out != NULL) {
		__atomic_store_n(orig_out, original, __ATOMIC_RELEASE);
	}
	__atomic_store_n(entry, (uintptr_t)replacement, __ATOMIC_RELEASE);
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	return 1;
}

static int (*orig_function_supported)(void *context);
static void (*gl_function_refused)(unsigned function);
static void (*orig_function_uniform)(void *context, unsigned index, size_t components, size_t count, const float *values);
static void (*gl_function_values)(void *context, unsigned function, unsigned index, size_t components, size_t count,
    const float *values);

static int
context_function(void *context)
{
	if (context == NULL) {
		return -1;
	}
	uint8_t *state = *(uint8_t **)((char *)context + 0x10);
	if (state == NULL) {
		return -1;
	}
	return (int)*(state + 0x10);
}

static int
my_function_supported(void *context)
{
	static uint8_t said[256];
	int (*orig)(void *) = __atomic_load_n(&orig_function_supported, __ATOMIC_ACQUIRE);
	int supported = orig != NULL ? orig(context) : 0;
	int function = context_function(context);

	if (!supported && function >= 0) {
		if (gl_function_refused != NULL) {
			gl_function_refused((unsigned)function);
		}
		if (!said[function & 255]) {
			said[function & 255] = 1;
			fprintf(stderr, "topaz-gl: CoreAnimation's GL renderer has no function %d\n", function);
		}
	}
	return supported;
}

static void
my_function_uniform(void *context, unsigned index, size_t components, size_t count, const float *values)
{
	int function = context_function(context);
	void (*orig)(void *, unsigned, size_t, size_t, const float *) =
	    __atomic_load_n(&orig_function_uniform, __ATOMIC_ACQUIRE);

	if (function >= 0 && gl_function_values != NULL) {
		gl_function_values(context, (unsigned)function, index, components, count, values);
	}
	if (orig != NULL) {
		orig(context, index, components, count, values);
	}
}

static void
gl_hooks(void *lib)
{
	size_t length = 0;
	const void *cache = _dyld_get_shared_cache_range(&length);
	int ok_sup;
	int ok_uni = 0;

	if (cache == NULL || lib == NULL) {
		return;
	}
	slide = (uintptr_t)cache - CACHE_BASE;
	gl_function_refused = (void (*)(unsigned))dlsym(lib, "redwood_gl_function_refused");
	gl_function_values = (void (*)(void *, unsigned, unsigned, size_t, size_t, const float *))dlsym(lib,
	    "redwood_gl_function_values");
	ok_sup = replace_virtual("function_supported", VSLOT(VT_GLES_CONTEXT, 0x378), FN_FUNCTION_SUPPORTED,
	    my_function_supported, (void **)&orig_function_supported);
	if (gl_function_values != NULL) {
		ok_uni = replace_virtual("function_uniform", VSLOT(VT_GLES_CONTEXT, 0x388), FN_FUNCTION_UNIFORM,
		    my_function_uniform, (void **)&orig_function_uniform);
	}
	fprintf(stderr, "topaz-gl: GLESContext hooks: function_supported %s, function_uniform %s\n",
	    ok_sup ? "on" : "OFF", ok_uni ? "on" : "OFF");
}

/* Async-signal-safe crash dump using pre-recorded image base addresses. */
static void
record_image_base(const void *addr, uintptr_t *out)
{
	Dl_info info;

	if (addr != NULL && dladdr(addr, &info) && info.dli_fbase != NULL) {
		*out = (uintptr_t)info.dli_fbase;
	}
}

static void
write_all(const char *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		ssize_t n = write(STDERR_FILENO, buf + off, len - off);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			break;
		}
		off += (size_t)n;
	}
}

static void
write_str(const char *s)
{
	size_t len = 0;

	while (s[len] != '\0') {
		len++;
	}
	write_all(s, len);
}

static void
write_hex(uintptr_t v)
{
	static const char hex[] = "0123456789abcdef";
	char buf[2 + sizeof(uintptr_t) * 2];
	size_t i = sizeof(buf);

	if (v == 0) {
		write_all("0x0", 3);
		return;
	}
	while (v != 0) {
		buf[--i] = hex[v & 0xf];
		v >>= 4;
	}
	buf[--i] = 'x';
	buf[--i] = '0';
	write_all(buf + i, sizeof(buf) - i);
}

static void
write_dec(int v)
{
	char buf[16];
	size_t i = sizeof(buf);
	unsigned u;

	if (v < 0) {
		write_all("-", 1);
		u = (unsigned)(-(v + 1)) + 1u;
	} else {
		u = (unsigned)v;
	}
	if (u == 0) {
		write_all("0", 1);
		return;
	}
	while (u != 0) {
		buf[--i] = (char)('0' + (u % 10));
		u /= 10;
	}
	write_all(buf + i, sizeof(buf) - i);
}

static void
topaz_where(const char *what, uintptr_t addr)
{
	write_str("topaz-crash: ");
	write_str(what);
	write_str(" ");
	write_hex(addr);
	if (crash_cache_base != 0 && addr >= crash_cache_base && addr - crash_cache_base < crash_cache_len) {
		write_str(" (dsc unslid ");
		write_hex(CACHE_BASE + (addr - crash_cache_base));
		write_str(")");
	}
	write_str("\n");
}

static void
topaz_crash(int sig, siginfo_t *si, void *uc_)
{
	ucontext_t *uc = (ucontext_t *)uc_;
	struct sigaction dfl;
	sigset_t mask;

	write_str("topaz-crash: signal ");
	write_dec(sig);
	write_str(" at address ");
	write_hex((uintptr_t)(si ? si->si_addr : NULL));
	write_str("\n");
	write_str("topaz-crash: bases inject=");
	write_hex(crash_inject_base);
	write_str(" gl=");
	write_hex(crash_gl_base);
	write_str(" osmesa=");
	write_hex(crash_osmesa_base);
	write_str(" dsc=");
	write_hex(crash_cache_base);
	write_str("\n");
	if (uc != NULL && uc->uc_mcontext != NULL) {
		topaz_where("pc", (uintptr_t)uc->uc_mcontext->__ss.__pc);
		topaz_where("lr", (uintptr_t)uc->uc_mcontext->__ss.__lr);
		topaz_where("sp", (uintptr_t)uc->uc_mcontext->__ss.__sp);
		topaz_where("fp", (uintptr_t)uc->uc_mcontext->__ss.__fp);
	}
	memset(&dfl, 0, sizeof(dfl));
	dfl.sa_handler = SIG_DFL;
	sigemptyset(&dfl.sa_mask);
	sigaction(sig, &dfl, NULL);
	sigemptyset(&mask);
	sigaddset(&mask, sig);
	sigprocmask(SIG_UNBLOCK, &mask, NULL);
	raise(sig);
}

static void
topaz_crash_handlers(void)
{
	struct sigaction sa;
	int sigs[] = { SIGSEGV, SIGBUS, SIGABRT, SIGILL, SIGTRAP, SIGFPE };

	crash_cache_base = (uintptr_t)_dyld_get_shared_cache_range(&crash_cache_len);
	record_image_base((const void *)(uintptr_t)&topaz_crash_handlers, &crash_inject_base);
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = topaz_crash;
	sa.sa_flags = SA_SIGINFO;
	sigemptyset(&sa.sa_mask);
	for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
		sigaction(sigs[i], &sa, NULL);
	}
}

/*
 * containermanagerd (both): they ask the user manager for the user's personas, of which this
 * system has none, again and again before giving up, and everything that needs a container
 * waits with them -- extensions (posters, widgets) are not registered at all. Told personas are
 * not supported, they do not ask. (darwin-redwood inject.c; address of this 16.7.16 cache.)
 */
#define FN_PERSONAS_ARE_SUPPORTED 0x1c4c699f8UL /* +[MCMUserIdentityCache personasAreSupported] */

static BOOL
personas_are_supported(__unused id self, __unused SEL selector)
{
	return NO;
}

static void
container_manager_fixes(void)
{
	size_t length = 0;
	const void *cache = _dyld_get_shared_cache_range(&length);
	Class cls = objc_getClass("MCMUserIdentityCache");
	Method method = cls ? class_getClassMethod(cls, sel_registerName("personasAreSupported")) : NULL;
	IMP original = method ? method_getImplementation(method) : NULL;

	if (cache == NULL || original == NULL ||
	    (uintptr_t)original != FN_PERSONAS_ARE_SUPPORTED + ((uintptr_t)cache - CACHE_BASE)) {
		fprintf(stderr, "topaz-cm: +[MCMUserIdentityCache personasAreSupported] not as expected: left alone\n");
		return;
	}
	method_setImplementation(method, (IMP)personas_are_supported);
	fprintf(stderr, "topaz-cm: container manager: no personas\n");
	FILE *f = fopen("/var/mobile/topaz-logs/inject.log", "a");      /* (launchd sends its stderr to /dev/null) */
	if (f != NULL) {
		fprintf(f, "%s[%d]: no personas\n", getprogname(), getpid());
		fclose(f);
	}
}

__attribute__((constructor))
static void
topaz_inject(void)
{
	const char *name = getprogname();
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	io_service_t gpu = 0;
	void *lib;
	const char *err;

	if (name != NULL && strncmp(name, "containermanagerd", 17) == 0) {
		container_manager_fixes();
		return;
	}
	if (name == NULL || strcmp(name, "backboardd") != 0 || access(TOPAZ_GL, R_OK) != 0) {
		return;
	}
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) == 0 && bootarg_has(args, "gl=0")) {
		syslog(LOG_NOTICE, "topaz: gl=0: CoreAnimation keeps its software renderer");
		return;
	}
	/* the kernel starts the GPU once the root filesystem is there: give it a moment */
	for (int i = 0; i < 50; i++) {
		gpu = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedwoodGPU"));
		if (gpu != 0) {
			break;
		}
		usleep(100000);
	}
	if (gpu == 0) {
		syslog(LOG_NOTICE, "topaz: no GPU service: software renderer");
		return;
	}
	IOObjectRelease(gpu);
	topaz_crash_handlers();
	lib = dlopen(TOPAZ_GL, RTLD_NOW);
	err = lib != NULL ? NULL : dlerror();
	if (lib != NULL) {
		record_image_base(dlsym(lib, "redwood_gl_function_refused"), &crash_gl_base);
		record_image_base(dlsym(lib, "OSMesaCreateContextAttribs"), &crash_osmesa_base);
		gl_hooks(lib);
	}
	fprintf(stderr, "topaz-crash: handlers set, GL %s\n", lib ? "loaded" : (err ? err : "unknown error"));
	syslog(LOG_NOTICE, "topaz: %s %s", TOPAZ_GL, lib ? "loaded" : (err ? err : "unknown error"));
}
