/*
 * GeForce / RTX 4090D GDRCopy hook — libgdr_geforce_hook.so
 *
 * ---------------------------------------------------------------------------
 * LD_PRELOAD 是怎么“绑架”符号的（动态链接，不是 patch libcuda）
 * ---------------------------------------------------------------------------
 *
 *   export LD_PRELOAD=$PWD/libgdr_geforce_hook.so
 *   ./gdrcopy_copylat
 *
 * 动态链接器（ld.so）加载顺序变成：
 *
 *   1. 先加载本 .so
 *   2. 再加载可执行文件依赖的 libc / libcuda.so.1 / libgdrapi
 *
 * 解析未定义符号时，从先加载的库开始搜。本文件导出了和 libc/libcuda
 * 同名的全局函数：
 *
 *   ioctl, cuMemAlloc, cuMemAlloc_v2, cuDeviceGetAttribute, ...
 *
 * GDRCopy / libcuda 里的 `call ioctl` / `bl cuMemAlloc` 会先命中我们，
 * 而不是原来的实现。这就是“绑架”：符号拦截，不改二进制文件偏移。
 *
 * 我们自己还要调用“真的”实现时，用 dlsym(RTLD_NEXT, "ioctl")：
 * 从本 .so 之后的库继续搜，拿到 libc 的 ioctl、libcuda 的 cuMemCreate。
 * 千万不要再调自己（否则递归死循环）。
 *
 * 绑不住的情况：对方用 syscall(SYS_ioctl) 而不是 libc ioctl()；
 * 或者静态链接了 CUDA。当前 575 libcuda + GDRCopy 走的是动态符号。
 *
 * urma_perftest 一类自己 dlopen(libcuda) 再 dlsym(handle, "cuMemAlloc_v2")
 * 的 loader，不会走 PLT，所以本文件也拦截 libc 的 dlsym()，把我们导出的
 * CUDA / ioctl 符号还回去。内部查“真符号”一律走 real_dlsym，避免递归。
 *
 * 全局 LD_PRELOAD / /etc/ld.so.preload：
 *   ioctl() 符号仍会被每个进程绑到本 so（无法避免），但函数体只在
 *   NVIDIA RM 设备（major 195 / /dev/nvidiactl / /dev/nvidiaN）上的
 *   RM_ALLOC / RM_ALLOC_OBJECT 成功之后才加锁、拆包。其它 fd（socket、
 *   tty、eventfd、/dev/null）只做一次 type/nr 判断就原样转发。
 *   构造函数不再 dlopen libcuda，也不打印 loaded（除非
 *   GDR_GEFORCE_VERBOSE=1）。
 *
 * 这里没有写死你 GDB 里的 libcuda 地址（2a515c / 0x47d9d0 等）。
 * 写死的是 RM 公开协议；hClient / hMemory / VA 运行时从 ioctl 里抓。
 *
 * ---------------------------------------------------------------------------
 * 功能（GeForce libcuda 从不发 REGISTER_VIDMEM，get_pages 会 0x57）
 * ---------------------------------------------------------------------------
 *   1. cuDeviceGetAttribute(116/110) 强制返回 1
 *   2. cuMemAlloc 改成 VMM，RM 里才有 class 0x40 的 hMemory
 *   3. hook ioctl，记下 CUDA 的 hClient/hDevice/hSubdevice/hVASpace/hMemory
 *   4. 自己 Alloc 0x503c + REGISTER_VA_SPACE + REGISTER_VIDMEM
 *
 * 内核仍用 aikitoria 575.64.05-p2p（GPU↔GPU BAR1 P2P）。本 hook 不管 BAR1 大小。
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

/* -------------------------------------------------------------------------- */
/* NVIDIA RM ioctl 线规（公开头文件，不是 libcuda 反汇编地址）
 *
 * ioctl(fd, _IOWR('F', nr, struct), &packet)
 *   nr=0x2B RM_ALLOC    新建对象，得到 handle
 *   nr=0x2A RM_CONTROL  对已有对象发 cmd（例如 0x503c0104）
 *
 * class 用来认出 CUDA 正在建什么；handle 本身每次运行都不同。
 * -------------------------------------------------------------------------- */

#define NV_IOCTL_MAGIC              'F'
#define NV_ESC_RM_ALLOC_OBJECT      0x28
#define NV_ESC_RM_CONTROL           0x2A
#define NV_ESC_RM_ALLOC             0x2B
#define NVIDIA_RM_MAJOR             195u

#define NV01_DEVICE_0               0x00000080u  /* GPU device */
#define NV20_SUBDEVICE_0            0x00002080u  /* 0x503c 的 parent */
#define FERMI_VASPACE_A             0x000090f1u  /* GPU VA space */
#define NV50_THIRD_PARTY_P2P        0x0000503cu  /* 第三方 P2P 登记本 */
#define NV01_MEMORY_LOCAL_USER      0x00000040u  /* 物理 FB，REGISTER_VIDMEM 要这个 */
#define NV01_MEMORY_LOCAL_PHYSICAL  0x000000c2u
#define NV01_MEMORY_LIST_FBMEM      0x00000082u

#define NV503C_FLAGS_TYPE_BAR1      0x00000001u
#define NV503C_CTRL_CMD_REGISTER_VA_SPACE  0x503c0102u
#define NV503C_CTRL_CMD_REGISTER_VIDMEM    0x503c0104u
#define NV503C_CTRL_CMD_UNREGISTER_VIDMEM  0x503c0105u

#define NV_OK                       0x00000000u
#define NV_ERR_INSERT_DUPLICATE_NAME 0x00000056u

#define GDR_PAGE                    0x10000ull

/* RM_ALLOC 旧包。GDB 里 x/8wx $x2 看到的就是这类字段。 */
typedef struct {
    uint32_t hRoot;
    uint32_t hObjectParent;
    uint32_t hObjectNew;
    uint32_t hClass;
    uint64_t pAllocParms;
    uint32_t paramsSize;
    uint32_t status;
} __attribute__((aligned(8))) nvos21_t;

typedef struct {
    uint32_t hRoot;
    uint32_t hObjectParent;
    uint32_t hObjectNew;
    uint32_t hClass;
    uint64_t pAllocParms;
    uint64_t pRightsRequested;
    uint32_t paramsSize;
    uint32_t flags;
    uint32_t status;
} __attribute__((aligned(8))) nvos64_t;

typedef struct {
    uint32_t hRoot;
    uint32_t hObjectParent;
    uint32_t hObjectNew;
    uint32_t hClass;
    uint32_t status;
} nvos05_t;

/* RM_CONTROL。cmd 在偏移 +8，就是你条件断点 *(uint32_t *)($x2+8) 盯的那个。 */
typedef struct {
    uint32_t hClient;
    uint32_t hObject;
    uint32_t cmd;
    uint32_t flags;
    uint64_t params;
    uint32_t paramsSize;
    uint32_t status;
} __attribute__((aligned(8))) nvos54_t;

typedef struct {
    uint32_t flags;
} nv503c_alloc_t;

typedef struct {
    uint32_t hVASpace;
    uint32_t pad;
    uint64_t vaSpaceToken;
} nv503c_register_vaspace_t;

typedef struct {
    uint32_t hMemory;
    uint32_t pad;
    uint64_t address;
    uint64_t size;
    uint64_t offset;
} nv503c_register_vidmem_t;

typedef struct {
    uint32_t hMemory;
} nv503c_unregister_vidmem_t;

_Static_assert(sizeof(nvos21_t) == 32, "NVOS21 size");
_Static_assert(sizeof(nvos64_t) == 48, "NVOS64 size");
_Static_assert(sizeof(nvos54_t) == 32, "NVOS54 size");
_Static_assert(sizeof(nv503c_register_vaspace_t) == 16, "REGISTER_VA_SPACE size");
_Static_assert(sizeof(nv503c_register_vidmem_t) == 32, "REGISTER_VIDMEM size");

/* -------------------------------------------------------------------------- */
/* Minimal CUDA driver types (CUDA 12.x layout)                               */
/* -------------------------------------------------------------------------- */

typedef int CUresult;
typedef int CUdevice;
typedef unsigned long long CUdeviceptr;
typedef unsigned long long CUmemGenericAllocationHandle;
typedef int CUdevice_attribute;
typedef int CUpointer_attribute;
typedef int CUmemAllocationGranularity_flags;

#define CUDA_SUCCESS 0
#define CUDA_ERROR_NOT_SUPPORTED 801
#define CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_WITH_CUDA_VMM_SUPPORTED 110
#define CU_DEVICE_ATTRIBUTE_GPU_DIRECT_RDMA_SUPPORTED 116
#define CU_POINTER_ATTRIBUTE_SYNC_MEMOPS 6
#define CU_MEM_ALLOCATION_TYPE_PINNED 0x1
#define CU_MEM_LOCATION_TYPE_DEVICE 0x1
#define CU_MEM_ACCESS_FLAGS_PROT_READWRITE 0x3
#define CU_MEM_ALLOC_GRANULARITY_MINIMUM 0x0

typedef struct {
    int type;
    int id;
} CUmemLocation;

typedef struct {
    unsigned int type;
    unsigned int requestedHandleTypes;
    CUmemLocation location;
    void *win32HandleMetaData;
    struct {
        unsigned char compressionType;
        unsigned char gpuDirectRDMACapable;
        unsigned short usage;
        unsigned char reserved[4];
    } allocFlags;
} CUmemAllocationProp;

typedef struct {
    CUmemLocation location;
    unsigned int flags;
} CUmemAccessDesc;

/* -------------------------------------------------------------------------- */
/* State                                                                      */
/* -------------------------------------------------------------------------- */

typedef CUresult (*fn_cuDeviceGetAttribute)(int *, CUdevice_attribute, CUdevice);
typedef CUresult (*fn_cuCtxGetDevice)(CUdevice *);
typedef CUresult (*fn_cuMemAlloc)(CUdeviceptr *, size_t);
typedef CUresult (*fn_cuMemFree)(CUdeviceptr);
typedef CUresult (*fn_cuMemGetAllocationGranularity)(size_t *, const CUmemAllocationProp *, CUmemAllocationGranularity_flags);
typedef CUresult (*fn_cuMemAddressReserve)(CUdeviceptr *, size_t, size_t, CUdeviceptr, unsigned long long);
typedef CUresult (*fn_cuMemAddressFree)(CUdeviceptr, size_t);
typedef CUresult (*fn_cuMemCreate)(CUmemGenericAllocationHandle *, size_t, const CUmemAllocationProp *, unsigned long long);
typedef CUresult (*fn_cuMemRelease)(CUmemGenericAllocationHandle);
typedef CUresult (*fn_cuMemMap)(CUdeviceptr, size_t, size_t, CUmemGenericAllocationHandle, unsigned long long);
typedef CUresult (*fn_cuMemUnmap)(CUdeviceptr, size_t);
typedef CUresult (*fn_cuMemSetAccess)(CUdeviceptr, size_t, const CUmemAccessDesc *, size_t);
typedef CUresult (*fn_cuPointerSetAttribute)(const void *, CUpointer_attribute, CUdeviceptr);
typedef int (*fn_ioctl)(int, unsigned long, ...);
typedef void *(*fn_dlsym)(void *, const char *);

static fn_ioctl real_ioctl;
static fn_dlsym real_dlsym;
static fn_cuDeviceGetAttribute real_cuDeviceGetAttribute;
static fn_cuCtxGetDevice real_cuCtxGetDevice;
static fn_cuMemAlloc real_cuMemAlloc;
static fn_cuMemAlloc real_cuMemAlloc_v2;
static fn_cuMemFree real_cuMemFree;
static fn_cuMemFree real_cuMemFree_v2;
static fn_cuMemGetAllocationGranularity real_cuMemGetAllocationGranularity;
static fn_cuMemAddressReserve real_cuMemAddressReserve;
static fn_cuMemAddressFree real_cuMemAddressFree;
static fn_cuMemCreate real_cuMemCreate;
static fn_cuMemRelease real_cuMemRelease;
static fn_cuMemMap real_cuMemMap;
static fn_cuMemUnmap real_cuMemUnmap;
static fn_cuMemSetAccess real_cuMemSetAccess;
static fn_cuPointerSetAttribute real_cuPointerSetAttribute;

/*
 * 运行时状态：全是这次进程 ioctl 抓到的，不是写死的。
 * target_gpu 来自环境变量 GPUDIRECT_GPU，默认 0。
 */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static int target_gpu;
static int nv_fd = -1;
static uint32_t h_client;
static uint32_t h_device;
static uint32_t h_subdevice;
static uint32_t h_vaspace;
static int n_device;
static int handles_ready;
static uint32_t h_tpp;
static int tpp_ready;
static int vas_registered;

static int capturing_memory;
static uint32_t captured_hmemory;

static int quiet;
static int verbose;
static int hook_ready;

typedef struct vmm_alloc {
    CUdeviceptr va;
    size_t size;
    CUmemGenericAllocationHandle phys;
    uint32_t hMemory;
    int replaced_cumemalloc;
    struct vmm_alloc *next;
} vmm_alloc_t;

static vmm_alloc_t *vmm_list;
