// SPDX-License-Identifier: BSD-2-Clause
// Darwin transport for a single ggml-hexagon device. The upstream
// scheduler emits real htp_opbatch_req descriptors. Dispatch synchronously
// through libcdsprpc and queue a response only after the output is ready.
#pragma once

extern "C" int baldur_ggml_device(unsigned *workers);
extern "C" void baldur_ggml_project(void *w,const float *x,float *y,uint32_t n,uint32_t k);
extern "C" void baldur_ggml_ack(uint32_t ops,uint64_t vectors);

static bool baldur_projection(const ggml_tensor *op) {
    const auto *w=op->src[0], *x=op->src[1];
    if (op->op!=GGML_OP_MUL_MAT || !w || !x || op->src[2] ||
        w->type!=GGML_TYPE_Q4_0 || x->type!=GGML_TYPE_F32 || op->type!=GGML_TYPE_F32 ||
        !ggml_is_contiguous(w) || !ggml_is_contiguous(x) || !ggml_is_contiguous(op))
        return false;
    const auto k=w->ne[0], n=w->ne[1];
    return k>0 && k<=8192 && !(k%32) && n>0 && n<=8192 && !(n%64) &&
           ggml_nbytes(w)<=(16u<<20) && w->ne[2]==1 && w->ne[3]==1 &&
           x->ne[0]==k && x->ne[1]>0 && x->ne[2]==1 && x->ne[3]==1 &&
           op->ne[0]==n && op->ne[1]==x->ne[1] && op->ne[2]==1 && op->ne[3]==1;
}

struct dspqueue_s {
    struct Entry {
        htp_opbatch_rsp rsp;
        dspqueue_buffer buffer;
    };
    std::deque<Entry> ready;
    uint64_t batches=0, ops=0, vectors=0;
    ~dspqueue_s() {
        fprintf(stderr,"baldur: ggml-hexagon batches=%llu ops=%llu HTP_vectors=%llu pending=%zu\n",
            (unsigned long long)batches,(unsigned long long)ops,(unsigned long long)vectors,ready.size());
    }
};

static int baldur_dispatch(dspqueue_t q,const htp_opbatch_req &req,const dspqueue_buffer &buf) {
    const size_t bs=sizeof(htp_buf_desc)*req.n_bufs, ts=sizeof(htp_tensor)*req.n_tensors;
    const size_t os=sizeof(htp_op_desc)*req.n_ops;
    if (!buf.ptr || bs+ts+os>buf.size || req.n_traces || req.n_bufs>HTP_OP_MAX_BUFS)
        return AEE_EFAILED;
    const auto *data=static_cast<const uint8_t *>(buf.ptr);
    const auto *blocks=reinterpret_cast<const htp_buf_desc *>(data);
    const auto *tensors=reinterpret_cast<const htp_tensor *>(data+bs);
    const auto *ops=reinterpret_cast<const htp_op_desc *>(data+bs+ts);
    auto view=[&](const htp_tensor &t,size_t size) -> uint8_t * {
        if (t.bi>=req.n_bufs || size>t.size) return nullptr;
        const auto &b=blocks[t.bi];
        if (!b.base || t.data>b.size || size>b.size-t.data) return nullptr;
        return reinterpret_cast<uint8_t *>(b.base)+t.data;
    };
    for (uint32_t i=0;i<req.n_ops;i++) {
        const auto &op=ops[i];
        if (op.opcode!=HTP_OP_MUL_MAT || (op.flags&HTP_OPFLAGS_STUB) || op.src[0]>=req.n_tensors ||
            op.src[1]>=req.n_tensors || op.dst[0]>=req.n_tensors) {
            fprintf(stderr,"baldur: unexpected queue opcode %u\n",op.opcode);
            return AEE_EUNSUPPORTEDAPI;
        }
        const auto &w=tensors[op.src[0]], &x=tensors[op.src[1]], &y=tensors[op.dst[0]];
        const uint32_t k=w.ne[0], n=w.ne[1], m=x.ne[1];
        if (!k || k>8192 || k%32 || !n || n>8192 || n%64 || !m ||
            w.type!=HTP_TYPE_Q4_0 || x.type!=HTP_TYPE_F32 || y.type!=HTP_TYPE_F32 ||
            x.ne[0]!=k || y.ne[0]!=n || y.ne[1]!=m ||
            w.nb[1]!=18*(k/32) || x.nb[1]!=k*4 || y.nb[1]!=n*4) return AEE_EFAILED;
        auto *wp=view(w,18*(k/32)*n);
        auto *xp=reinterpret_cast<const float *>(view(x,size_t(m)*k*4));
        auto *yp=reinterpret_cast<float *>(view(y,size_t(m)*n*4));
        if (!wp || !xp || !yp || size_t(18)*(k/32)*n>(16u<<20)) return AEE_EFAILED;
        for (uint32_t j=0;j<m;++j)
            baldur_ggml_project(wp,xp+size_t(j)*k,yp+size_t(j)*n,n,k);
        ++q->ops;
        q->vectors+=m;
    }
    return AEE_SUCCESS;
}

extern "C" int dspqueue_write(dspqueue_t q,uint32_t flags,uint32_t nb,dspqueue_buffer *buf,
                              uint32_t bytes,const uint8_t *msg,uint32_t) {
    if (!q || flags || nb!=1 || !buf || !msg || bytes!=sizeof(htp_opbatch_req)) return AEE_EFAILED;
    htp_opbatch_req req;
    memcpy(&req,msg,sizeof(req));
    const uint64_t before=q->vectors;
    const auto start=std::chrono::steady_clock::now();
    int rc=baldur_dispatch(q,req,*buf);
    if (rc) return rc;
    htp_opbatch_rsp rsp{};
    rsp.seq=req.seq;
    rsp.n_bufs=req.n_bufs;
    rsp.n_tensors=req.n_tensors;
    rsp.n_ops=req.n_ops;
    rsp.status=HTP_STATUS_OK;
    rsp.usecs=uint32_t(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now()-start).count());
    ++q->batches;
    baldur_ggml_ack(req.n_ops,q->vectors-before);
    if (q->batches==1)
        fprintf(stderr,"baldur: first upstream queue response seq=%llu ops=%u vectors=%llu\n",
            (unsigned long long)rsp.seq,rsp.n_ops,(unsigned long long)q->vectors);
    q->ready.push_back({rsp,*buf});
    return AEE_SUCCESS;
}

extern "C" int dspqueue_read(dspqueue_t q,uint32_t *flags,uint32_t cap,uint32_t *nb,
                             dspqueue_buffer *buf,uint32_t max,uint32_t *bytes,uint8_t *msg,uint32_t) {
    if (!q || !flags || !cap || !nb || !buf || !bytes || !msg || max<sizeof(htp_opbatch_rsp) ||
        q->ready.empty()) return AEE_EFAILED;
    const auto &r=q->ready.front();
    *flags=0;
    *nb=1;
    *buf=r.buffer;
    *bytes=sizeof(r.rsp);
    memcpy(msg,&r.rsp,sizeof(r.rsp));
    q->ready.pop_front();
    return AEE_SUCCESS;
}
