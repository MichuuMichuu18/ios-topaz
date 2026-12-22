#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>

#define RGPU_SERVICE                    "RedwoodGPU"
#define RGPU_SEL_GEM_CLOSE              0x09u
#define RGPU_SEL_MSM_GET_PARAM          0x40u
#define RGPU_SEL_MSM_GEM_NEW            0x42u
#define RGPU_SEL_MSM_GEM_INFO           0x43u
#define RGPU_SEL_MSM_GEM_CPU_PREP       0x44u
#define RGPU_SEL_MSM_GEM_CPU_FINI       0x45u
#define RGPU_SEL_MSM_GEM_SUBMIT         0x46u
#define RGPU_SEL_MSM_WAIT_FENCE         0x47u
#define RGPU_SEL_MSM_SUBMITQUEUE_NEW    0x4au
#define RGPU_SEL_MSM_SUBMITQUEUE_CLOSE  0x4bu
#define RGPU_SEL_SURFACE                0x7eu
#define RGPU_SURFACE_DESCRIBE           0xffffffffu

#define MSM_PARAM_GPU_ID                0x01u
#define MSM_PARAM_GMEM_SIZE             0x02u
#define MSM_PARAM_CHIP_ID               0x03u
#define MSM_PARAM_GMEM_BASE             0x06u
#define MSM_PARAM_VA_START              0x0eu
#define MSM_PARAM_VA_SIZE               0x0fu
#define MSM_PARAM_HIGHEST_BANK_BIT      0x10u

#define MSM_INFO_GET_OFFSET             0x00u
#define MSM_INFO_GET_IOVA               0x01u
#define MSM_BO_WC                       0x00010002u
#define MSM_PREP_READ                   0x01u
#define MSM_SUBMIT_CMD_BUF              0x01u
#define MSM_SUBMIT_BO_READ              0x01u
#define MSM_SUBMIT_BO_WRITE             0x02u
#define CP_MEM_WRITE                    0x3du

struct drm_gem_close {
	uint32_t handle;
	uint32_t pad;
};

struct drm_msm_timespec {
	int64_t tv_sec;
	int64_t tv_nsec;
};

struct drm_msm_param {
	uint32_t pipe;
	uint32_t param;
	uint64_t value;
	uint32_t len;
	uint32_t pad;
};

struct drm_msm_gem_new {
	uint64_t size;
	uint32_t flags;
	uint32_t handle;
};

struct drm_msm_gem_info {
	uint32_t handle;
	uint32_t info;
	uint64_t value;
	uint32_t len;
	uint32_t pad;
};

struct drm_msm_gem_cpu_prep {
	uint32_t handle;
	uint32_t op;
	struct drm_msm_timespec timeout;
};

struct drm_msm_gem_cpu_fini {
	uint32_t handle;
};

struct drm_msm_gem_submit_cmd {
	uint32_t type;
	uint32_t submit_idx;
	uint32_t submit_offset;
	uint32_t size;
	uint32_t pad;
	uint32_t nr_relocs;
	union {
		uint64_t relocs;
		uint64_t iova;
	};
};

struct drm_msm_gem_submit_bo {
	uint32_t flags;
	uint32_t handle;
	uint64_t presumed;
};

struct drm_msm_gem_submit {
	uint32_t flags;
	uint32_t fence;
	uint32_t nr_bos;
	uint32_t nr_cmds;
	uint64_t bos;
	uint64_t cmds;
	int32_t fence_fd;
	uint32_t queueid;
	uint64_t in_syncobjs;
	uint64_t out_syncobjs;
	uint32_t nr_in_syncobjs;
	uint32_t nr_out_syncobjs;
	uint32_t syncobj_stride;
	uint32_t pad;
};

struct drm_msm_wait_fence {
	uint32_t fence;
	uint32_t flags;
	struct drm_msm_timespec timeout;
	uint32_t queueid;
};

struct drm_msm_submitqueue {
	uint32_t flags;
	uint32_t prio;
	uint32_t id;
};

struct redwood_surface_req {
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

_Static_assert(sizeof(struct drm_gem_close) == 8, "gem_close");
_Static_assert(sizeof(struct drm_msm_param) == 24, "param");
_Static_assert(sizeof(struct drm_msm_gem_new) == 16, "gem_new");
_Static_assert(sizeof(struct drm_msm_gem_info) == 24, "gem_info");
_Static_assert(sizeof(struct drm_msm_gem_cpu_prep) == 24, "cpu_prep");
_Static_assert(sizeof(struct drm_msm_gem_cpu_fini) == 4, "cpu_fini");
_Static_assert(sizeof(struct drm_msm_gem_submit_cmd) == 32, "submit_cmd");
_Static_assert(sizeof(struct drm_msm_gem_submit_bo) == 16, "submit_bo");
_Static_assert(sizeof(struct drm_msm_gem_submit) == 72, "gem_submit");
_Static_assert(sizeof(struct drm_msm_wait_fence) == 32, "wait_fence");
_Static_assert(sizeof(struct drm_msm_submitqueue) == 12, "submitqueue");
_Static_assert(sizeof(struct redwood_surface_req) == 40, "surface_req");

static inline uint32_t
pm4_parity(uint32_t v)
{
	return (1u - ((uint32_t)__builtin_popcount(v) & 1u)) & 1u;
}

static inline uint32_t
type7(uint32_t op, uint32_t cnt)
{
	op &= 0x7fu;
	cnt &= 0x7fffu;
	return (7u << 28) | (op << 16) | (pm4_parity(op) << 23) |
	       cnt | (pm4_parity(cnt) << 15);
}

static kern_return_t
rgpu_call(io_connect_t conn, uint32_t sel, void *buf, size_t sz)
{
	size_t out_sz = sz;
	return IOConnectCallStructMethod(conn, sel, buf, sz, buf, &out_sz);
}

static void
deadline_raw(uint64_t ns, struct drm_msm_timespec *tv)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC_RAW, &t);
	uint64_t nsec = (uint64_t)t.tv_nsec + (ns % 1000000000ull);
	tv->tv_sec = (int64_t)t.tv_sec + (int64_t)(ns / 1000000000ull) +
	    (int64_t)(nsec / 1000000000ull);
	tv->tv_nsec = (int64_t)(nsec % 1000000000ull);
}

static int
print_param(io_connect_t conn, uint32_t param, const char *name)
{
	struct drm_msm_param p = { .param = param };
	kern_return_t kr = rgpu_call(conn, RGPU_SEL_MSM_GET_PARAM, &p, sizeof(p));
	if (kr != 0) {
		printf("param %s failed kr=0x%x\n", name, kr);
		return -1;
	}
	printf("%s=0x%08llx\n", name, (unsigned long long)p.value);
	return 0;
}

int
main(void)
{
	io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching(RGPU_SERVICE));
	if (svc == 0) {
		printf("RedwoodGPU service not found\n");
		return 1;
	}
	io_connect_t conn = 0;
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
	IOObjectRelease(svc);
	if (kr != 0 || conn == 0) {
		printf("IOServiceOpen(RedwoodGPU) failed kr=0x%x\n", kr);
		return 1;
	}

	int fail = 0;
	fail |= print_param(conn, MSM_PARAM_GPU_ID, "gpu_id");
	fail |= print_param(conn, MSM_PARAM_CHIP_ID, "chip_id");
	fail |= print_param(conn, MSM_PARAM_GMEM_SIZE, "gmem_sz");
	fail |= print_param(conn, MSM_PARAM_GMEM_BASE, "gmem_base");
	fail |= print_param(conn, MSM_PARAM_VA_START, "va_start");
	fail |= print_param(conn, MSM_PARAM_VA_SIZE, "va_size");
	fail |= print_param(conn, MSM_PARAM_HIGHEST_BANK_BIT, "hbb");

	struct drm_msm_submitqueue q = { .prio = 0 };
	kr = rgpu_call(conn, RGPU_SEL_MSM_SUBMITQUEUE_NEW, &q, sizeof(q));
	if (kr != 0) {
		printf("SUBMITQUEUE_NEW failed kr=0x%x\n", kr);
		IOServiceClose(conn);
		return 1;
	}

	struct drm_msm_gem_new gem = { .size = 0x4000, .flags = MSM_BO_WC };
	kr = rgpu_call(conn, RGPU_SEL_MSM_GEM_NEW, &gem, sizeof(gem));
	if (kr != 0 || gem.handle == 0) {
		printf("GEM_NEW failed kr=0x%x handle=%u\n", kr, gem.handle);
		rgpu_call(conn, RGPU_SEL_MSM_SUBMITQUEUE_CLOSE, &q.id, sizeof(q.id));
		IOServiceClose(conn);
		return 1;
	}

	struct drm_msm_gem_info info = { .handle = gem.handle, .info = MSM_INFO_GET_IOVA };
	kr = rgpu_call(conn, RGPU_SEL_MSM_GEM_INFO, &info, sizeof(info));
	if (kr != 0 || info.value == 0) {
		printf("GEM_INFO(IOVA) failed kr=0x%x iova=0x%llx\n", kr, (unsigned long long)info.value);
		fail = 1;
		goto out_close_gem;
	}
	uint64_t bo_iova = info.value;

	mach_vm_address_t addr = 0;
	mach_vm_size_t mapped = 0;
	kr = IOConnectMapMemory64(conn, gem.handle, mach_task_self(), &addr, &mapped, kIOMapAnywhere);
	if (kr != 0 || addr == 0) {
		printf("IOConnectMapMemory64 failed kr=0x%x\n", kr);
		fail = 1;
		goto out_close_gem;
	}
	printf("mapped handle=%u iova=0x%llx va=0x%llx size=0x%llx\n",
	    gem.handle, (unsigned long long)bo_iova,
	    (unsigned long long)addr, (unsigned long long)mapped);

	volatile uint32_t *ib = (volatile uint32_t *)(uintptr_t)addr;
	uint64_t dst_iova = bo_iova + 0x100u;
	ib[0] = type7(CP_MEM_WRITE, 3u);
	ib[1] = (uint32_t)(dst_iova & 0xffffffffull);
	ib[2] = (uint32_t)(dst_iova >> 32);
	ib[3] = 0xc0ffee42u;
	ib[0x40] = 0xdeadbeefu;

	struct drm_msm_gem_cpu_fini fini = { .handle = gem.handle };
	(void)rgpu_call(conn, RGPU_SEL_MSM_GEM_CPU_FINI, &fini, sizeof(fini));

	struct drm_msm_gem_submit_bo sbo = {
		.flags = MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE,
		.handle = gem.handle,
	};
	struct drm_msm_gem_submit_cmd scmd = {
		.type = MSM_SUBMIT_CMD_BUF,
		.submit_idx = 0,
		.submit_offset = 0,
		.size = 16,
	};
	struct drm_msm_gem_submit sub = {
		.nr_bos = 1,
		.nr_cmds = 1,
		.bos = (uint64_t)(uintptr_t)&sbo,
		.cmds = (uint64_t)(uintptr_t)&scmd,
		.queueid = q.id,
	};
	kr = rgpu_call(conn, RGPU_SEL_MSM_GEM_SUBMIT, &sub, sizeof(sub));
	if (kr != 0) {
		printf("GEM_SUBMIT failed kr=0x%x\n", kr);
		fail = 1;
		goto out_unmap;
	}

	struct drm_msm_wait_fence wf = { .fence = sub.fence, .queueid = q.id };
	deadline_raw(2000000000ull, &wf.timeout);
	kern_return_t wkr = rgpu_call(conn, RGPU_SEL_MSM_WAIT_FENCE, &wf, sizeof(wf));

	struct drm_msm_gem_cpu_prep prep = { .handle = gem.handle, .op = MSM_PREP_READ };
	deadline_raw(2000000000ull, &prep.timeout);
	kern_return_t pkr = rgpu_call(conn, RGPU_SEL_MSM_GEM_CPU_PREP, &prep, sizeof(prep));

	uint32_t got = ib[0x40];
	printf("fence=%u presumed=0x%llx wait=0x%x prep=0x%x got=0x%08x %s\n",
	    sub.fence, (unsigned long long)sbo.presumed, wkr, pkr, got,
	    (wkr == 0 && pkr == 0 && got == 0xc0ffee42u) ? "PASS" : "FAIL");
	if (wkr != 0 || pkr != 0 || got != 0xc0ffee42u) {
		fail = 1;
	}

	struct redwood_surface_req sreq = {
		.surface = 1u,
		.handle = RGPU_SURFACE_DESCRIBE,
	};
	kern_return_t skr = rgpu_call(conn, RGPU_SEL_SURFACE, &sreq, sizeof(sreq));
	printf("surface(1) describe kr=0x%x %ux%u row=%u fmt=0x%08x size=0x%llx planes=%u\n",
	    skr, sreq.width, sreq.height, sreq.row_bytes, sreq.pixel_format,
	    (unsigned long long)sreq.size, sreq.planes);

out_unmap:
	IOConnectUnmapMemory64(conn, gem.handle, mach_task_self(), addr);
out_close_gem:
	{
		struct drm_gem_close gc = { .handle = gem.handle };
		rgpu_call(conn, RGPU_SEL_GEM_CLOSE, &gc, sizeof(gc));
	}
	rgpu_call(conn, RGPU_SEL_MSM_SUBMITQUEUE_CLOSE, &q.id, sizeof(q.id));
	IOServiceClose(conn);
	return fail ? 1 : 0;
}
