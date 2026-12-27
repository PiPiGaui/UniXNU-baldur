#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build a Darwin arm64 llama.cpp benchmark with the optional Baldur Q4_0 path."""
import argparse
from pathlib import Path
import subprocess

REV = 'fd36a77cf9f29abaabf0ab43dbd0667110077e15'
ROOT = Path(__file__).resolve().parents[1]


def run(*args):
    subprocess.run(args, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('source', type=Path, help='local llama.cpp Git checkout containing ' + REV)
    parser.add_argument('output', type=Path, help='new output directory outside the checkout')
    parser.add_argument('--hexagon', action='store_true',
                        help='use upstream ggml-hexagon scheduling and the Darwin FastRPC transport')
    args = parser.parse_args()
    base = args.output.resolve()
    base.mkdir(parents=True, exist_ok=False)
    src, build = base / 'src', base / 'build'
    # Work in a separate checkout so no user source files are overwritten.
    run('git', 'clone', '--local', '--no-checkout', args.source.resolve(), src)
    run('git', '-C', src, 'checkout', '--detach', REV)
    cpu = src / 'ggml/src/ggml-cpu/ggml-cpu.c'
    s = cpu.read_text()
    at = s.index('void ggml_compute_forward_mul_mat(')
    start = s.rfind('\n', 0, at) + 1
    mode = '#define BALDUR_HEXAGON_QUEUE 1\n' if args.hexagon else ''
    s = s[:start] + mode + '#include "baldur-ggml.h"\n' + s[start:]
    for path in (ROOT / 'scripts/baldur-ggml.h', ROOT / 'package/BaldurHTP/bh.h'):
        cpu.with_name(path.name).write_bytes(path.read_bytes())
    barrier = s.index('    ggml_barrier(params->threadpool);', s.index('void ggml_compute_forward_mul_mat('))
    at = s.index('#if GGML_USE_LLAMAFILE', barrier)
    # Inputs have been quantized to Q8_0 by ggml. All workers take the
    # same path and synchronize before reading the shared output.
    hook = '''    const char *b_on=getenv("BALDUR_GGML_HTP");
    if (b_on && b_on[0]=='1' && !params->use_ref && src0->type==GGML_TYPE_Q4_0 &&
        src1->type==GGML_TYPE_F32 && vec_dot_type==GGML_TYPE_Q8_0 &&
        dst->type==GGML_TYPE_F32 && ne00>0 && ne00<=8192 && ne00%32==0 &&
        ne01<=8192 && ne11==1 && ne02==1 && ne03==1 && ne12==1 && ne13==1 &&
        ggml_is_contiguous(src0) && ggml_is_contiguous(dst) && ggml_nbytes(src0)<=(16U<<20)) {
        if (ith==0) b_q4(src0,params->wdata,dst->data);
        ggml_barrier(params->threadpool);
        ggml_compute_forward_mul_mat_scale(params,dst);
        return;
    }
'''
    cpu.write_text(s if args.hexagon else s[:at] + hook + s[at:])
    if args.hexagon:
        run('python3', ROOT / 'scripts/baldur-hexagon.py', src)
    # Invalidate any packed copies before the source model can be freed
    # and its addresses reused by a second model in the same process.
    model = src / 'src/llama-model.cpp'
    s = model.read_text()
    destructor = 'llama_model::~llama_model() {'
    at = s.index(destructor)
    s = (s[:at] + 'extern "C" void baldur_ggml_drop(void);\n'
         'extern "C" void baldur_ggml_pack(ggml_tensor **, size_t);\n' +
         destructor + '\n    baldur_ggml_drop();' + s[at+len(destructor):])
    at = s.index('\n', s.index('    load_tensors_hadamard();'))
    model.write_text(s[:at] + '''
    const char *b_on = getenv("BALDUR_GGML_HTP");
    if (b_on && b_on[0]=='1') {
        std::vector<ggml_tensor *> tensors;
        for (auto &entry : tensors_by_name) tensors.push_back(entry.second);
        baldur_ggml_pack(tensors.data(),tensors.size());
    }''' + s[at:])
    simple = src / 'examples/simple/simple.cpp'
    s = simple.read_text()
    at = s.index('\n', s.index('model_params.n_gpu_layers = ngl;'))
    simple.write_text(s[:at] + '\n    model_params.use_extra_bufts = false;' + s[at:])
    run('cmake', '-S', src, '-B', build, '-DCMAKE_BUILD_TYPE=Release',
        '-DGGML_HEXAGON=' + ('ON' if args.hexagon else 'OFF'), '-DGGML_HEXAGON_STUB=OFF',
        '-DBUILD_SHARED_LIBS=OFF', '-DGGML_METAL=OFF', '-DGGML_OPENMP=OFF',
        '-DGGML_BLAS=OFF', '-DGGML_NATIVE=OFF', '-DGGML_CPU_ARM_ARCH=armv8.2-a+fp16+dotprod',
        '-DLLAMA_OPENSSL=OFF', '-DLLAMA_BUILD_SERVER=OFF', '-DLLAMA_BUILD_TESTS=OFF',
        '-DLLAMA_BUILD_UI=OFF', '-DLLAMA_BUILD_EXAMPLES=ON')
    run('cmake', '--build', build, '-j8', '--target', 'llama-bench', 'llama-simple')
    for target in ('llama-bench', 'llama-simple'):
        binary = build / 'bin' / target
        run('codesign', '-f', '-s', '-', binary)
        run('shasum', '-a', '256', binary)


if __name__ == '__main__':
    main()
