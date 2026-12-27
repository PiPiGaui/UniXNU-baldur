/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Userspace Qualcomm FastRPC compatibility library (libcdsprpc.dylib) backed by
 * kernel IOKit BaldurCdsp / BaldurCdspUserClient zero-copy SMMU transport.
 *
 * Implements standard Hexagon SDK / llama.cpp / QNN symbols:
 *   - remote_handle_open / remote_handle_close / remote_handle_invoke
 *   - remote_handle64_open / remote_handle64_close / remote_handle64_invoke
 *   - remote_handle_control (GET_DSP_INFO), remote_session_control (UNSIGNED_MODULE)
 *   - rpcmem_init / rpcmem_deinit / rpcmem_alloc / rpcmem_free / rpcmem_to_fd
 */
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../package/BaldurCdsp/BaldurCdspAbi.h"

#define AEE_SUCCESS      0
#define AEE_EFAILED      1
#define AEE_ENOMEMORY    2
#define AEE_EBADPARM     14
#define AEE_EUNSUPPORTED 20
#define AEE_ENOSUCH      39

#define DSPRPC_CONTROL_UNSIGNED_MODULE 2U
#define DSPRPC_GET_DSP_INFO            2U

#define REMOTE_SCALARS_INBUFS(sc)   (((uint32_t)(sc) >> 16) & 0xFFU)
#define REMOTE_SCALARS_OUTBUFS(sc)  (((uint32_t)(sc) >> 8)  & 0xFFU)
#define REMOTE_SCALARS_MAKEX(a,m,in,out,inh,outh) \
	((((uint32_t)(a)&7U)<<29)|(((uint32_t)(m)&31U)<<24)|(((uint32_t)(in)&0xFFU)<<16)| \
	 (((uint32_t)(out)&0xFFU)<<8)|(((uint32_t)(inh)&0xFU)<<4)|((uint32_t)(outh)&0xFU))

typedef uint32_t remote_handle;
typedef uint64_t remote_handle64;

typedef struct {
	void  *pv;
	size_t nLen;
} remote_buf;

typedef struct {
	int32_t  fd;
	uint32_t offset;
} remote_dma_handle;

typedef union {
	remote_buf        buf;
	remote_handle     h;
	remote_handle64   h64;
	remote_dma_handle dma;
} remote_arg;

struct remote_rpc_control_unsigned_module {
	int domain;
	int enable;
};

struct remote_dsp_capability {
	uint32_t domain;
	uint32_t attribute_ID;
	uint32_t capability;
};

#define MAX_RPCMEM_SLOTS 32U

struct rpcmem_slot {
	bool          used;
	bool          imported;
	uint32_t      handle;
	void         *va;
	uint64_t      size;
	uint32_t      iova;
	uint64_t      dsp_addr;
};

static pthread_mutex_t    g_lock = PTHREAD_MUTEX_INITIALIZER;
static io_connect_t       g_conn = IO_OBJECT_NULL;
static bool               g_attached = false;
static bool               g_unsigned_pd = false;
static bool               g_listener_ready = false;
static uint32_t           g_shell_handle = 0U;
static struct rpcmem_slot g_mem[MAX_RPCMEM_SLOTS];

#define BALDUR_HEX_DIR "/usr/local/lib/hexagon/"

struct baldur_host_image {
	void    *data;
	uint32_t len;
};

static int
load_host_image(const char *path, uint32_t max_bytes, struct baldur_host_image *im)
{
	memset(im, 0, sizeof(*im));
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		return errno == ENOENT ? AEE_ENOSUCH : AEE_EFAILED;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
	    (uint64_t)st.st_size > max_bytes) {
		close(fd);
		return AEE_EBADPARM;
	}
	im->len = (uint32_t)st.st_size;
	im->data = malloc(im->len);
	if (!im->data) {
		close(fd);
		return AEE_ENOMEMORY;
	}
	size_t off = 0U;
	while (off < im->len) {
		ssize_t n = read(fd, (uint8_t *)im->data + off, im->len - off);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) {
			free(im->data);
			memset(im, 0, sizeof(*im));
			close(fd);
			return AEE_EFAILED;
		}
		off += (size_t)n;
	}
	close(fd);
	return AEE_SUCCESS;
}

static void
free_shell_locked(void)
{
	if (g_shell_handle == 0U || g_conn == IO_OBJECT_NULL) {
		g_shell_handle = 0U;
		return;
	}
	struct baldur_cdsp_free_dma_req freq = { g_shell_handle, 0U };
	(void)IOConnectCallStructMethod(g_conn, BALDUR_CDSP_SEL_FREE_DMA,
	                                &freq, sizeof(freq), NULL, NULL);
	g_shell_handle = 0U;
}

static int
upload_shell_locked(struct baldur_cdsp_attach_req *req)
{
	struct baldur_host_image im;
	int rc = load_host_image(BALDUR_HEX_DIR "fastrpc_shell_unsigned_3", 2U << 20, &im);
	if (rc == AEE_ENOSUCH) {
		rc = load_host_image(BALDUR_HEX_DIR "fastrpc_shell_unsigned", 2U << 20, &im);
	}
	if (rc == AEE_ENOSUCH) {
		fprintf(stderr, "CDSP: no external shell in %s, trying zero-length INIT_CREATE_ATTR\n",
		        BALDUR_HEX_DIR);
		return AEE_SUCCESS;
	}
	if (rc != AEE_SUCCESS) return rc;

	struct baldur_cdsp_alloc_dma_req areq = { im.len, 0U, 0U };
	struct baldur_cdsp_alloc_dma_out aout;
	memset(&aout, 0, sizeof(aout));
	size_t asz = sizeof(aout);
	kern_return_t kr = IOConnectCallStructMethod(g_conn, BALDUR_CDSP_SEL_ALLOC_DMA,
	                                             &areq, sizeof(areq), &aout, &asz);
	if (kr != KERN_SUCCESS || aout.handle == 0U) {
		free(im.data);
		return AEE_ENOMEMORY;
	}
	g_shell_handle = aout.handle;

	mach_vm_address_t va = 0;
	mach_vm_size_t mapped = 0;
	kr = IOConnectMapMemory64(g_conn, aout.handle, mach_task_self(), &va, &mapped, kIOMapAnywhere);
	if (kr != KERN_SUCCESS || va == 0 || mapped < im.len) {
		if (kr == KERN_SUCCESS && va != 0) {
			(void)IOConnectUnmapMemory64(g_conn, aout.handle, mach_task_self(), va);
		}
		free(im.data);
		free_shell_locked();
		return AEE_EFAILED;
	}
	memcpy((void *)(uintptr_t)va, im.data, im.len);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	(void)IOConnectUnmapMemory64(g_conn, aout.handle, mach_task_self(), va);
	free(im.data);

	req->file_handle = aout.handle;
	req->file_size   = im.len;
	req->file_offset = 0U;
	return AEE_SUCCESS;
}

static int
start_listener_locked(void)
{
	struct baldur_host_image skel, ggml;
	int ra = load_host_image(BALDUR_HEX_DIR "libbaldur_htp_skel.so", 64U << 20, &skel);
	int rb = load_host_image(BALDUR_HEX_DIR "libggml-htp-v81.so", 64U << 20, &ggml);
	if (ra != AEE_SUCCESS && rb != AEE_SUCCESS) {
		fprintf(stderr, "CDSP: neither libbaldur_htp_skel.so nor libggml-htp-v81.so found in %s\n",
		        BALDUR_HEX_DIR);
		return AEE_ENOSUCH;
	}

	struct baldur_cdsp_listener_req lreq;
	memset(&lreq, 0, sizeof(lreq));
	lreq.skel.ptr = (uint64_t)(uintptr_t)skel.data;
	lreq.skel.len = skel.len;
	lreq.ggml.ptr = (uint64_t)(uintptr_t)ggml.data;
	lreq.ggml.len = ggml.len;

	struct baldur_cdsp_listener_out lout;
	memset(&lout, 0, sizeof(lout));
	size_t lsz = sizeof(lout);
	kern_return_t kr = IOConnectCallStructMethod(g_conn, BALDUR_CDSP_SEL_LISTENER_START,
	                                             &lreq, sizeof(lreq), &lout, &lsz);
	free(skel.data);
	free(ggml.data);

	if (kr != KERN_SUCCESS || lsz != sizeof(lout)) {
		fprintf(stderr, "CDSP: listener start failed kr=0x%x\n", (unsigned)kr);
		return AEE_EFAILED;
	}
	if (lout.dsp_retval != 0) {
		fprintf(stderr, "CDSP: listener init dsp_rv=0x%x hdl=%u\n",
		        (unsigned)lout.dsp_retval, lout.handle);
		return lout.dsp_retval;
	}
	fprintf(stderr, "CDSP: listener handle=%u ready\n", lout.handle);
	return AEE_SUCCESS;
}

static int
ensure_connected_locked(void)
{
	if (g_conn != IO_OBJECT_NULL) return 0;
	io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
	                                               IOServiceMatching(BALDUR_CDSP_SERVICE_NAME));
	if (svc == IO_OBJECT_NULL) {
		return AEE_ENOSUCH;
	}
	kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0U, &g_conn);
	IOObjectRelease(svc);
	if (kr != KERN_SUCCESS || g_conn == IO_OBJECT_NULL) {
		g_conn = IO_OBJECT_NULL;
		return AEE_EFAILED;
	}
	return 0;
}

static int
ensure_attached_locked(void)
{
	int rc = ensure_connected_locked();
	if (rc != 0) return rc;
	if (!g_attached) {
		struct baldur_cdsp_attach_req req;
		struct baldur_cdsp_attach_out out;
		memset(&req, 0, sizeof(req));
		memset(&out, 0, sizeof(out));
		req.pd    = g_unsigned_pd ? BALDUR_CDSP_PD_USER : BALDUR_CDSP_PD_ROOT;
		req.attrs = g_unsigned_pd ? BALDUR_FASTRPC_MODE_UNSIGNED_MODULE : 0U;

		if (g_unsigned_pd) {
			rc = upload_shell_locked(&req);
			if (rc != AEE_SUCCESS) return rc;
		}

		size_t outSz = sizeof(out);
		const uint32_t sel = g_unsigned_pd ? BALDUR_CDSP_SEL_INIT_CREATE : BALDUR_CDSP_SEL_INIT_ATTACH;
		kern_return_t kr = IOConnectCallStructMethod(g_conn, sel, &req, sizeof(req), &out, &outSz);
		if (kr != KERN_SUCCESS || outSz != sizeof(out) || out.dsp_retval != 0 || out.pd != req.pd) {
			fprintf(stderr, "CDSP: attach/create failed sel=%u kr=0x%x rv=0x%x shell=%u attrs=%u\n",
			        sel, (unsigned)kr, (unsigned)out.dsp_retval, req.file_size, req.attrs);
			free_shell_locked();
			return out.dsp_retval ? out.dsp_retval : AEE_EFAILED;
		}
		g_attached = true;
	}
	if (g_unsigned_pd && !g_listener_ready) {
		rc = start_listener_locked();
		if (rc != AEE_SUCCESS) return rc;
		g_listener_ready = true;
	}
	return AEE_SUCCESS;
}

static struct rpcmem_slot *
find_rpcmem_by_ptr_locked(const void *ptr)
{
	if (!ptr) return NULL;
	const uintptr_t p = (uintptr_t)ptr;
	for (uint32_t i = 0U; i < MAX_RPCMEM_SLOTS; ++i) {
		if (!g_mem[i].used || !g_mem[i].va) continue;
		const uintptr_t b = (uintptr_t)g_mem[i].va;
		if (p >= b && (p - b) < (uintptr_t)g_mem[i].size) {
			return &g_mem[i];
		}
	}
	return NULL;
}

void rpcmem_init(void)
{
	pthread_mutex_lock(&g_lock);
	(void)ensure_connected_locked();
	pthread_mutex_unlock(&g_lock);
}

void rpcmem_deinit(void)
{
	pthread_mutex_lock(&g_lock);
	for (uint32_t i = 0U; i < MAX_RPCMEM_SLOTS; ++i) {
		if (!g_mem[i].used) continue;
		if (g_conn != IO_OBJECT_NULL) {
			if (g_mem[i].va && !g_mem[i].imported) {
				(void)IOConnectUnmapMemory64(g_conn, g_mem[i].handle, mach_task_self(),
				                             (mach_vm_address_t)(uintptr_t)g_mem[i].va);
			}
			struct baldur_cdsp_free_dma_req freq = { g_mem[i].handle, 0U };
			(void)IOConnectCallStructMethod(g_conn, BALDUR_CDSP_SEL_FREE_DMA,
			                                &freq, sizeof(freq), NULL, NULL);
		}
		memset(&g_mem[i], 0, sizeof(g_mem[i]));
	}
	if (g_conn != IO_OBJECT_NULL) {
		IOServiceClose(g_conn);
		g_conn = IO_OBJECT_NULL;
		g_attached = false;
	}
	g_shell_handle = 0U;
	g_listener_ready = false;
	g_unsigned_pd = false;
	pthread_mutex_unlock(&g_lock);
}

void *rpcmem_alloc(int heapid, uint32_t flags, int size)
{
	(void)heapid;
	if (size <= 0) return NULL;
	pthread_mutex_lock(&g_lock);
	if (ensure_connected_locked() != 0) {
		pthread_mutex_unlock(&g_lock);
		return NULL;
	}
	int slot = -1;
	for (uint32_t i = 0U; i < MAX_RPCMEM_SLOTS; ++i) {
		if (!g_mem[i].used) { slot = (int)i; break; }
	}
	if (slot < 0) {
		pthread_mutex_unlock(&g_lock);
		return NULL;
	}

	struct baldur_cdsp_alloc_dma_req req = { (uint64_t)size, flags, 0U };
	struct baldur_cdsp_alloc_dma_out out;
	memset(&out, 0, sizeof(out));
	size_t outSz = sizeof(out);
	kern_return_t kr = IOConnectCallStructMethod(g_conn, BALDUR_CDSP_SEL_ALLOC_DMA,
	                                             &req, sizeof(req), &out, &outSz);
	if (kr != KERN_SUCCESS || out.handle == 0U) {
		pthread_mutex_unlock(&g_lock);
		return NULL;
	}

	mach_vm_address_t addr = 0;
	mach_vm_size_t mappedSz = 0;
	kr = IOConnectMapMemory64(g_conn, out.handle, mach_task_self(), &addr, &mappedSz, kIOMapAnywhere);
	if (kr != KERN_SUCCESS || addr == 0) {
		struct baldur_cdsp_free_dma_req freq = { out.handle, 0U };
		(void)IOConnectCallStructMethod(g_conn, BALDUR_CDSP_SEL_FREE_DMA,
		                                &freq, sizeof(freq), NULL, NULL);
		pthread_mutex_unlock(&g_lock);
		return NULL;
	}

	g_mem[slot].used     = true;
	g_mem[slot].handle   = out.handle;
	g_mem[slot].va       = (void *)(uintptr_t)addr;
	g_mem[slot].size     = out.size;
	g_mem[slot].iova     = out.iova;
	g_mem[slot].dsp_addr = out.dsp_addr;
	void *ret = g_mem[slot].va;
	pthread_mutex_unlock(&g_lock);
	return ret;
}

void *rpcmem_alloc2(int heapid, uint32_t flags, size_t size)
{
	if (size == 0U || size > BALDUR_CDSP_MAX_DMA_BYTES) return NULL;
	return rpcmem_alloc(heapid, flags, (int)size);
}

/* Import a complete, immutable model range. The caller keeps its own VA
 * alive until rpcmem_free. Older kernels return unsupported, preserving
 * the existing copy path. */
int baldur_rpcmem_import_input(const void *ptr, size_t size)
{
	const uintptr_t p = (uintptr_t)ptr;
	if (!p || !size || size > BALDUR_CDSP_MAX_DMA_BYTES || p + size < p) return -1;
	pthread_mutex_lock(&g_lock);
	struct rpcmem_slot *slot = NULL;
	int result = -1;
	if (!g_attached || g_conn == IO_OBJECT_NULL) goto done;
	for (uint32_t i = 0; i < MAX_RPCMEM_SLOTS; ++i) {
		if (!g_mem[i].used) { slot = &g_mem[i]; continue; }
		const uintptr_t b = (uintptr_t)g_mem[i].va;
		if (b < p + size && p < b + g_mem[i].size) goto done;
	}
	if (slot) {
		struct baldur_cdsp_import_input_req req = { p, size };
		struct baldur_cdsp_alloc_dma_out out = {0};
		size_t bytes = sizeof(out);
		kern_return_t kr = IOConnectCallStructMethod(g_conn, BALDUR_CDSP_SEL_IMPORT_INPUT,
		    &req, sizeof(req), &out, &bytes);
		if (!kr && bytes == sizeof(out) && out.handle && out.size == size) {
			*slot = (struct rpcmem_slot){ .used = true, .imported = true,
			    .handle = out.handle, .va = (void *)p, .size = size,
			    .iova = out.iova, .dsp_addr = out.dsp_addr };
			result = 0;
		}
	}
done:
	pthread_mutex_unlock(&g_lock);
	return result;
}

void rpcmem_free(void *po)
{
	if (!po) return;
	pthread_mutex_lock(&g_lock);
	struct rpcmem_slot *s = find_rpcmem_by_ptr_locked(po);
	if (s && g_conn != IO_OBJECT_NULL) {
		if (!s->imported) {
			(void)IOConnectUnmapMemory64(g_conn, s->handle, mach_task_self(),
			                             (mach_vm_address_t)(uintptr_t)s->va);
		}
		struct baldur_cdsp_free_dma_req freq = { s->handle, 0U };
		(void)IOConnectCallStructMethod(g_conn, BALDUR_CDSP_SEL_FREE_DMA,
		                                &freq, sizeof(freq), NULL, NULL);
		memset(s, 0, sizeof(*s));
	}
	pthread_mutex_unlock(&g_lock);
}

int rpcmem_to_fd(void *po)
{
	pthread_mutex_lock(&g_lock);
	struct rpcmem_slot *s = find_rpcmem_by_ptr_locked(po);
	int fd = s ? (int)s->handle : -1;
	pthread_mutex_unlock(&g_lock);
	return fd;
}

int remote_session_control(uint32_t req, void *data, uint32_t datalen)
{
	pthread_mutex_lock(&g_lock);
	if (req == DSPRPC_CONTROL_UNSIGNED_MODULE) {
		if (!data || datalen < sizeof(struct remote_rpc_control_unsigned_module)) {
			pthread_mutex_unlock(&g_lock);
			return AEE_EBADPARM;
		}
		const struct remote_rpc_control_unsigned_module *cfg =
		    (const struct remote_rpc_control_unsigned_module *)data;
		if ((cfg->domain != 3 && cfg->domain != -1) || g_attached) {
			pthread_mutex_unlock(&g_lock);
			return AEE_EBADPARM;
		}
		g_unsigned_pd = (cfg->enable != 0);
		pthread_mutex_unlock(&g_lock);
		return AEE_SUCCESS;
	}
	pthread_mutex_unlock(&g_lock);
	return AEE_EUNSUPPORTED;
}

int remote_handle_control(uint32_t req, void *data, uint32_t datalen)
{
	pthread_mutex_lock(&g_lock);
	if (req == DSPRPC_GET_DSP_INFO) {
		if (!data || datalen < sizeof(struct remote_dsp_capability)) {
			pthread_mutex_unlock(&g_lock);
			return AEE_EBADPARM;
		}
		struct remote_dsp_capability *cap = data;
		if (cap->domain != 3U || cap->attribute_ID >= BALDUR_CDSP_MAX_DSP_ATTRS) {
			pthread_mutex_unlock(&g_lock);
			return AEE_EBADPARM;
		}
		int rc = ensure_connected_locked();
		if (rc != 0) {
			pthread_mutex_unlock(&g_lock);
			return rc;
		}
		struct baldur_cdsp_dsp_info_out out;
		memset(&out, 0, sizeof(out));
		size_t outSz = sizeof(out);
		kern_return_t kr = IOConnectCallStructMethod(g_conn, BALDUR_CDSP_SEL_GET_DSP_INFO,
		                                             NULL, 0U, &out, &outSz);
		pthread_mutex_unlock(&g_lock);
		if (kr || outSz != sizeof(out) || out.dsp_retval) {
			return out.dsp_retval ? out.dsp_retval : AEE_EFAILED;
		}
		if (cap->attribute_ID >= out.count) return AEE_EBADPARM;
		cap->capability = cap->attribute_ID ? out.attrs[cap->attribute_ID] : 1U;
		return AEE_SUCCESS;
	}
	pthread_mutex_unlock(&g_lock);
	return AEE_EUNSUPPORTED;
}

int remote_handle_invoke(remote_handle h, uint32_t scalars, remote_arg *pra)
{
	const uint32_t nin  = REMOTE_SCALARS_INBUFS(scalars);
	const uint32_t nout = REMOTE_SCALARS_OUTBUFS(scalars);
	const uint32_t nbufs = nin + nout;
	if (scalars & 0xFFU) return AEE_EUNSUPPORTED;
	if (nbufs > BALDUR_CDSP_MAX_ARGS || (nbufs > 0U && !pra)) return AEE_EBADPARM;

	pthread_mutex_lock(&g_lock);
	int rc = ensure_attached_locked();
	if (rc != 0) {
		pthread_mutex_unlock(&g_lock);
		return rc;
	}

	struct baldur_cdsp_invoke_req req;
	struct baldur_cdsp_invoke_out out;
	memset(&req, 0, sizeof(req));
	memset(&out, 0, sizeof(out));
	req.handle = h;
	req.sc     = scalars;
	req.nbufs  = nbufs;
	req.timeout_ms = 5000U;

	for (uint32_t i = 0U; i < nbufs; ++i) {
		struct rpcmem_slot *s = find_rpcmem_by_ptr_locked(pra[i].buf.pv);
		if (s && (((uintptr_t)pra[i].buf.pv - (uintptr_t)s->va) & 0xFFFU) == 0U) {
			req.args[i].flags      = BALDUR_CDSP_ARG_DMA_HANDLE;
			req.args[i].dma_handle = s->handle;
			req.args[i].ptr        = (uint64_t)((uintptr_t)pra[i].buf.pv - (uintptr_t)s->va);
			req.args[i].len        = (uint32_t)pra[i].buf.nLen;
		} else {
			req.args[i].flags      = BALDUR_CDSP_ARG_INLINE;
			req.args[i].ptr        = (uint64_t)(uintptr_t)pra[i].buf.pv;
			req.args[i].len        = (uint32_t)pra[i].buf.nLen;
		}
	}

	size_t outSz = sizeof(out);
	kern_return_t kr = IOConnectCallStructMethod(g_conn, BALDUR_CDSP_SEL_INVOKE,
	                                             &req, sizeof(req), &out, &outSz);
	pthread_mutex_unlock(&g_lock);
	if (kr != KERN_SUCCESS || outSz != sizeof(out) || out.transport_rc != 0) return AEE_EFAILED;
	return out.dsp_retval;
}

int remote_handle64_invoke(remote_handle64 h, uint32_t scalars, remote_arg *pra)
{
	if (h > UINT32_MAX) return AEE_EBADPARM;
	return remote_handle_invoke((remote_handle)h, scalars, pra);
}

static int
open_module_uri(const char *name, remote_handle *ph, bool multidomain)
{
	if (!name || !ph) return AEE_EBADPARM;
	*ph = 0U;
	const size_t n = strlen(name) + 1U;
	if (n > UINT32_MAX) return AEE_EBADPARM;

	uint32_t in0[2] = { (uint32_t)n, 256U };
	uint32_t out0[2] = { 0U, 0U };
	char dlerr[256];
	memset(dlerr, 0, sizeof(dlerr));
	remote_arg args[4];
	args[0].buf.pv = in0;           args[0].buf.nLen = sizeof(in0);
	args[1].buf.pv = (void *)name;  args[1].buf.nLen = n;
	args[2].buf.pv = out0;          args[2].buf.nLen = sizeof(out0);
	args[3].buf.pv = dlerr;         args[3].buf.nLen = sizeof(dlerr);
	const int rv = remote_handle_invoke(
	    multidomain ? 8U : 0U,
	    multidomain ? 0x02020200U : 0x00020200U,
	    args);
	dlerr[sizeof(dlerr) - 1U] = '\0';
	if (rv != AEE_SUCCESS || out0[1] != 0U || out0[0] == 0U) {
		fprintf(stderr, "CDSP: open rc=0x%x dlErr=0x%x hdl=0x%x uri=%s err=%s\n",
		        (unsigned)rv, out0[1], out0[0], name, dlerr);
		if (rv != AEE_SUCCESS) return rv;
		return out0[1] ? (int32_t)out0[1] : AEE_ENOSUCH;
	}
	*ph = out0[0];
	return AEE_SUCCESS;
}

int remote_handle_open(const char *name, remote_handle *ph)
{
	return open_module_uri(name, ph, false);
}

int remote_handle64_open(const char *name, remote_handle64 *ph)
{
	if (!ph) return AEE_EBADPARM;
	*ph = 0ULL;
	remote_handle h = 0U;
	const int rv = open_module_uri(name, &h, true);
	if (rv == AEE_SUCCESS) *ph = (remote_handle64)h;
	return rv;
}

int remote_handle_close(remote_handle h)
{
	uint32_t in0[2] = { h, 128U };
	uint32_t out0[1] = { 0U };
	char dlerr[128];
	memset(dlerr, 0, sizeof(dlerr));
	remote_arg args[3];
	args[0].buf.pv = in0;   args[0].buf.nLen = sizeof(in0);
	args[1].buf.pv = out0;  args[1].buf.nLen = sizeof(out0);
	args[2].buf.pv = dlerr; args[2].buf.nLen = sizeof(dlerr);
	int rv = remote_handle_invoke(0U, REMOTE_SCALARS_MAKEX(0U, 1U, 1U, 2U, 0U, 0U), args);
	return rv ? rv : (int32_t)out0[0];
}

int remote_handle64_close(remote_handle64 h)
{
	if (h > UINT32_MAX) return AEE_EBADPARM;
	uint32_t in0[2] = { (uint32_t)h, 128U };
	uint32_t out0 = 0U;
	char dlerr[128];
	memset(dlerr, 0, sizeof(dlerr));
	remote_arg args[3];
	args[0].buf.pv = in0;   args[0].buf.nLen = sizeof(in0);
	args[1].buf.pv = &out0; args[1].buf.nLen = sizeof(out0);
	args[2].buf.pv = dlerr; args[2].buf.nLen = sizeof(dlerr);
	int rv = remote_handle_invoke(8U, 0x03010200U, args);
	return rv ? rv : (int32_t)out0;
}

#ifdef BALDUR_HTP_SMOKE
int main(void)
{
	struct remote_rpc_control_unsigned_module cfg = { .domain = 3, .enable = 1 };
	const char *uri =
	    "file:///libbaldur_htp_skel.so?baldur_htp_skel_handle_invoke&_modver=1.0&_dom=cdsp";
	remote_handle64 h = 0ULL;
	uint32_t caps[8] = { 0 };

	int rc = remote_session_control(DSPRPC_CONTROL_UNSIGNED_MODULE, &cfg, sizeof(cfg));
	if (rc != 0) goto done;

	rc = remote_handle64_open(uri, &h);
	if (rc != 0) goto done;

	remote_arg a0 = { .buf = { caps, sizeof(caps) } };
	rc = remote_handle64_invoke(h, 0x02000100U, &a0);
	if (rc != 0) goto done;

	printf("HTP get_caps: ABI=%u arch=%u HVX=%u workers=%u max_ops=%u\n",
	       caps[0], caps[1], caps[2], caps[3], caps[7]);
	if (caps[0] != 1U || caps[1] != 81U || caps[2] != 128U) {
		rc = AEE_EFAILED;
		goto done;
	}

	uint32_t hdr[4] = { 0x42414C44U, 16U, 0x5A5A5A5AU, 0U };
	uint32_t src[16], dst[16], rcpt[5];
	for (uint32_t i = 0U; i < 16U; ++i) src[i] = 0x10203040U + i * 0x01010101U;
	memset(dst, 0, sizeof(dst));
	memset(rcpt, 0, sizeof(rcpt));
	remote_arg ax[4] = {
		{ .buf = { hdr, sizeof(hdr) } },
		{ .buf = { src, sizeof(src) } },
		{ .buf = { dst, sizeof(dst) } },
		{ .buf = { rcpt, sizeof(rcpt) } },
	};
	rc = remote_handle64_invoke(h, 0x04020200U, ax);
	if (rc != 0) goto done;
	for (uint32_t i = 0U; i < 16U; ++i) {
		if (dst[i] != (src[i] ^ hdr[2])) {
			fprintf(stderr, "HTP xor_smoke mismatch at %u: got=0x%x want=0x%x\n",
			        i, dst[i], src[i] ^ hdr[2]);
			rc = AEE_EFAILED;
			goto done;
		}
	}
	printf("HTP xor_smoke: PASS 64B (rcpt=%x/%u/%x arch=%u ok=%u)\n",
	       rcpt[0], rcpt[1], rcpt[2], rcpt[3], rcpt[4]);

done:
	if (h != 0ULL) (void)remote_handle64_close(h);
	rpcmem_deinit();
	printf("HTP smoke rc=0x%x\n", (unsigned)rc);
	return rc ? 1 : 0;
}
#endif
