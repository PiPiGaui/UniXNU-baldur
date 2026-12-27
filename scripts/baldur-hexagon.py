#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Select the single-CDSP Darwin transport in the pinned llama.cpp build copy."""
from pathlib import Path
import sys


def adapt(src):
    root = src / 'ggml/src/ggml-hexagon'
    cmake = root / 'CMakeLists.txt'
    # Use the upstream scheduler, graph builder and op-batch descriptors.
    # Only interface declarations come from the host-only headers.
    s = cmake.read_text()
    cmake.write_text(s[:s.index('if (GGML_HEXAGON_STUB)')] + '''
ggml_add_backend_library(${TARGET_NAME} ${HEXAGON_HOST_SOURCES})
target_include_directories(${TARGET_NAME} PRIVATE . stub htp)
target_compile_features(${TARGET_NAME} PRIVATE cxx_std_17)
''')
    (root / 'baldur-htp-queue.h').write_bytes(Path(__file__).with_name('baldur-htp-queue.h').read_bytes())
    backend = root / 'ggml-hexagon.cpp'
    s = backend.read_text()

    def region(start, end, code, after=''):
        nonlocal s
        i = s.index(start, s.index(after))
        j = s.index(end, i+len(start))
        s = s[:i] + code + s[j:]

    # Host-side descriptor buffers use a unique ID for deduplication.
    # The FastRPC model client owns the actual DSP mappings.
    region('    ggml_hexagon_rpcmem_block(size_t size)', '\n};', '''
    ggml_hexagon_rpcmem_block(size_t bytes) {
        static std::atomic<int> next{1};
        void *p=nullptr;
        if (posix_memalign(&p,16384,bytes)) throw std::bad_alloc();
        base=static_cast<uint8_t *>(p);
        size=bytes;
        fd=next.fetch_add(1);
    }
    ~ggml_hexagon_rpcmem_block() { std::free(base); }
''')
    region('    void mmap() {', '    void alloc(size_t size)', '''
    void mmap() { mapped=mem!=nullptr; }
    void unmap() { mapped=false; }

''')
    region('    const std::string & dom_name = config.domain_name;', '    // Allocate buffers and state', '''
    if (config.domain_id!=3 || phys_idx || virt_idx || !config.mdev_group.empty())
        throw std::runtime_error("Baldur supports a single CDSP");
    unsigned workers=0;
    int arch=baldur_ggml_device(&workers);
    if (arch!=81 || !workers || workers>HTP_OP_MAX_NHVX)
        throw std::runtime_error("missing v81 HVX workers");
    this->n_threads=workers;
    this->n_hvx=workers;
    this->n_hmx=0;
    this->vtcm_size=8U<<20;
    this->queue=new dspqueue_s();
    this->valid_queue=true;
    GGML_LOG_INFO("ggml-hex: %s Baldur FastRPC v%d workers=%u\\n",c_name(),arch,workers);
''')
    region('    // Start dspqueue/opbatch processing', '\n}', '    this->valid_session=true;')
    region('    int err;', '    for (auto & it : this->cpy_fence_slots)', '',
           'void ggml_hexagon_session::release()')
    region('    if (opt_etm) {', '\n}', '''
    if (valid_queue) {
        delete queue;
        queue=nullptr;
        valid_queue=false;
    }''', 'void ggml_hexagon_session::release()')
    region('    system_req_payload domain_info', '    // Populate domain IDs', '',
           'static void ggml_hexagon_discover_devices()')
    region('    int hw_arch = 0;', '    size_t MiB =', '''
    unsigned workers=0;
    const int hw_arch=baldur_ggml_device(&workers);
    opt_arch=hw_arch;
''')
    region('    // Parse device configuration', '    // Resolve domain info', '''
    opt_ndev=1;
    opt_device_configs[0].physical_idx=0;
    opt_device_configs[0].virtual_idx=0;
    opt_device_configs[0].name="HTP0";
    opt_device_configs[0].mdev_group.clear();
    opt_hostbuf=false;
    opt_dma64=false;
    opt_opfusion=opt_oplower=opt_rt_repack=0;
    opt_etm=opt_nhmx=0;
    opt_vmem=2046*MiB;
    opt_mbuf_static=108*MiB;
''')
    region('    if (str_profile) {', '    reg->context =', '    opt_profile=0;\n',
           'static void ggml_hexagon_init(')
    region('            auto nErr = htpdrv_init();', '            ggml_hexagon_init(&reg);', '''
            const char *enabled=getenv("BALDUR_GGML_HTP");
            if (!enabled || enabled[0]!='1') return NULL;
''')
    s = s.replace('(htpdrv_has_read_noblock() ? 50 : 0)', '0')
    s = ''.join(line for line in s.splitlines(keepends=True)
                if not ('const char * str_' in line and ('str_arch ' in line or 'str_ndev ' in line)))
    s = s.replace('#include "htp-lower.h"', '#include "htp-lower.h"\n#include "baldur-htp-queue.h"')
    # The Qualcomm solver describes SDK-specific tiles. The Darwin
    # transport has its own Q4_TILE layout and accepts only that shape.
    s = s.replace('supp = htp_kparams_check(sess, op);', 'supp = baldur_projection(op);')
    s = s.replace('GGML_ASSERT(htp_kparams_solve(sess, node));',
                  'GGML_ASSERT(baldur_projection(n));')
    # This queue is synchronous. Let ggml perform host copies directly.
    for key in ('async', 'events'):
        i = s.index('true,', s.index('/* .' + key + ' ', s.index('props->caps = {')))
        s = s[:i] + 'false,' + s[i+5:]
    for symbol in ('cpy_tensor_async', 'event_record', 'event_wait', 'device_event_new',
                   'device_event_free', 'device_event_synchronize'):
        s = s.replace('*/ ggml_backend_hexagon_' + symbol + ',', '*/ NULL,')
    backend.write_text(s)
    simple = src / 'examples/simple/simple.cpp'
    s = simple.read_text()
    s = s.replace('ctx_params.no_perf = false;',
                  'ctx_params.no_perf = false;\n    ctx_params.offload_kqv = false;')
    simple.write_text(s)


if __name__ == '__main__':
    adapt(Path(sys.argv[1]))
