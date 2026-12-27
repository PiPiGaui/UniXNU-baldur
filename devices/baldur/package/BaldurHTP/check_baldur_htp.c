// SPDX-License-Identifier: BSD-2-Clause
/* Host reference checks for the v81 packed and fused op layouts. */
#include "bh.h"
#include <assert.h>
#include <stdio.h>

static void check_tiles(void)
{
    enum { N=576, K=288, G=K/32 };
    B raw[N*G*18], tiled[sizeof(raw)], q8[G*34];
    BhQ8Tile x[G];
    float dst[N];
    BhQ4Request req={1,0,128,N,K};
    assert(bh_q4_range(req,sizeof(tiled)+128));
    assert(!bh_q4_range(req,sizeof(tiled)+127));
    req.offset=1;
    assert(!bh_q4_range(req,sizeof(tiled)+128));
    req.offset=UINT32_MAX-127;
    assert(!bh_q4_range(req,sizeof(tiled)));
    req.offset=0;
    req.k=0;
    assert(!bh_q4_range(req,sizeof(tiled)));
    for (U i=0;i<G;i++) {
        uint16_t s=bh_half((float)(i+1)/1024);
        __builtin_memcpy(q8+34*i,&s,2);
        for (U j=0;j<32;j++) q8[34*i+2+j]=(B)(73*i+23*j);
    }
    for (U i=0;i<N*G;i++) {
        uint16_t s=bh_half(((int)(i%25)-12)/256.f);
        __builtin_memcpy(raw+18*i,&s,2);
        for (U j=0;j<16;j++) raw[18*i+2+j]=(B)(37*i+7*j+i/17);
    }
    bh_tile_q4(tiled,raw,N,K);
    bh_tile_q8(x,q8,K);
    Job job={.d={.op=Q4_TILE,.m=1,.n=N,.k=K},.x=(B *)x,.w=tiled,.y=(B *)dst};
    assert(!shape(job.d,&job.z) && job.z.wb==sizeof(raw));
    assert(job.z.xb==sizeof(x) && job.z.yb==sizeof(dst));
    for (U id=0;id<8;id++) assert(!run(job,id,8,NULL));
    for (U i=0;i<N;i++) {
        float expected=0;
        for (U g=0;g<G;g++) {
            const B *w=raw+(i*G+g)*18;
            int dot=0;
            for (U j=0;j<32;j++)
                dot+=(((w[2+j%16]>>(4*(j/16)))&15)-8)*(int8_t)q8[g*34+2+j];
            expected+=dot*((g+1)/1024.f)*(((int)((i*G+g)%25)-12)/256.f);
        }
        assert(dst[i]==expected);
    }
    job.d.n--;
    assert(shape(job.d,&job.z)==BAD);
}

int main(void)
{
    check_tiles();
    /* Check both tie directions and exponent carries against native FP16. */
    for (U i=0; i<0x7bff; ++i) {
        union { uint16_t bits; H f; } a={(uint16_t)i}, b={(uint16_t)(i+1)};
        float mid=((float)a.f + (float)b.f)*0.5f;
        assert(bh_half(mid) == i+(i&1));
        assert(bh_half(-mid) == (0x8000U | (i+(i&1))));
        assert(bh_half((float)a.f) == i);
    }
    enum { M = 3, N = 72, K = 256 };
    H x[M*K], dense[N*K+N], y[M*N];
    union { B bytes[N*K/2+4*N]; H half[N*K/4+2*N]; } weights = {0};
    H *pal = weights.half + N*K/4;
    for (U i=0; i<M*K; ++i) x[i] = ((int)(i%11)-5)*0.125f;
    for (U i=0; i<2*N; ++i) pal[i] = ((int)(i%23)-11)*0.0625f;
    for (U i=0; i<N*K; ++i) {
        U ix = (i*7+i/13)%16;
        weights.bytes[i/2] |= ix << (4*(i%2));
        dense[i] = pal[i/(8*K)*16+ix];
    }
    for (U n=0; n<N; ++n) dense[N*K+n] = (int)(n%7)-3;
    for (U kind=0; kind<2; ++kind) {
        Job j = { .d = { .op = kind ? FUSED_MM : LUT4, .m=M, .n=N, .k=K,
                          .r = kind ? BH_BIAS | BH_RELU : 0 },
                  .x=(const B*)x, .w=kind ? (const B*)dense : weights.bytes, .y=(B*)y };
        assert(!shape(j.d, &j.z));
        assert(j.z.wb == (kind ? sizeof(dense) : sizeof(weights)));
        assert(j.z.yb == sizeof(y) && j.z.xb == sizeof(x));
        for (U worker=0; worker<8; ++worker) assert(!run(j,worker,8,NULL));
        for (U m=0; m<M; ++m) for (U n=0; n<N; ++n) {
            float f=0;
            for (U k=0; k<K; ++k) f+=(float)x[m*K+k]*(float)dense[n*K+k];
            if (kind) {
                f+=dense[N*K+n];
                if (f<0) f=0;
            }
            assert(y[m*N+n]==(H)f);
        }
        if (kind) j.d.r=4;
        else j.d.k=K-1;
        assert(shape(j.d,&j.z)==BAD);
    }
    /* Exhaustively test exactly representable halfs, then exercise the
     * byte pairing and the four-channel tail on distinct rows. */
    for (U h=0;h<65536;h++) {
        if ((h&0x7fff)>=0x3400) continue;
        union { uint16_t b; H f; } in={(uint16_t)h}, scaled={(uint16_t)bh_scaled(h)};
        assert((float)scaled.f==8.f*(float)in.f);
    }
    B bits[68*K*3/2];
    uint16_t raw[68*K];
    for(U i=0;i<68*K;++i) {
        dense[i]=((int)((i*733+i/107)%247)-123)/512.f;
        raw[i]=bh_half(dense[i]);
    }
    assert(bh_pack12(bits,raw,68,K));
    Job z={ .d={.op=MM12,.m=1,.n=68,.k=K}, .x=(B*)x,.w=bits,.y=(B*)y };
    assert(!shape(z.d,&z.z) && z.z.wb==sizeof(bits));
    for(U id=0;id<3;id++) assert(!run(z,id,3,NULL));
    for(U n=0;n<68;n++) {
        float f=0;
        for(U k=0;k<K;k++) f+=(float)x[k]*dense[n*K+k];
        assert(y[n]==(H)f);
    }
    raw[0]=0x3400;
    assert(!bh_pack12(bits,raw,68,K));
    raw[0]=0x1001;
    assert(!bh_pack12(bits,raw,68,K));
    z.d.n=67;
    assert(shape(z.d,&z.z)==BAD);
    /* A non-symmetric permutation catches channel reversal in the
     * six-stage transpose. Check two consecutive packed layers. */
    struct { BhSparse spec; BhRow rows[128]; } plan = {
        .spec = { .layers=2, .k=64, .n={64,64}, .relu=1 }
    };
    static B scratch[SLICE] __attribute__((aligned(128)));
    H input[64*64], output[64*64];
    for(U i=0;i<64;i++) {
        U idx=bh_channel(i), src=bh_channel((11*i+17)%64);
        assert(bh_channel(idx)==i);
        BhRow *u=plan.rows+idx;
        u->count=1;
        u->pairs[0].column=src;
        u->pairs[0].half=bh_half(0.5f);
        u[64].count=1;
        u[64].pairs[0].column=idx;
        u[64].pairs[0].half=bh_half(1.0f);
        u[64].bias=0.25f;
    }
    for(U i=0;i<64*64;i++) input[i]=((int)(i%119)-52)*0.0625f;
    assert(!bh_sparse_check(&plan.spec,sizeof(plan),sizeof(input),sizeof(output)));
    assert(!bh_sparse_run(&plan.spec,input,output,scratch));
    for(U i=0;i<64*64;i++) {
        float val=input[(i&~63U)+(i*11+17)%64];
        assert(output[i]==(H)((val>0 ? val*0.5f : 0)+0.25f));
    }
    plan.rows[0].pairs[0].column=64;
    assert(bh_sparse_check(&plan.spec,sizeof(plan),sizeof(input),sizeof(output))==BAD);
    /* Diagonal + repeated sparse projection. Model the seven stages
     * of vdelta on bytes independently of the schedule builder. */
    struct { BhSparse s; BhRow rows[192]; } proj={
        .s={.layers=1,.k=192,.n={192},.relu=1}
    };
    BhProject compiled[BH_LAYERS];
    for(U i=0;i<192;i++) {
        BhRow *r=proj.rows+bh_channel(i);
        r->count=4;
        r->bias=0.25f;
        for(U j=0;j<3;j++) r->pairs[j].half=bh_half(0.125f);
        r->pairs[3].column=bh_channel(i);
        r->pairs[3].half=bh_half(-0.75f);
    }
    /* Odd slopes permute every low-bit prefix. Odd translations
     * ensure no off-diagonal edge coincides with the diagonal. */
    for(U mul=1;mul<64;mul+=2) for(U add=1;add<64;add+=2) {
        for(U i=0;i<192;i++) for(U j=0;j<3;j++)
            proj.rows[bh_channel(i)].pairs[j].column=bh_channel(64*j+(i*mul+add)%64);
        assert(bh_project_plan(&proj.s,compiled));
        B switches[128], tmp[128];
        for(U i=0;i<128;i++) switches[i]=i;
        for(U step=64;step;step>>=1) {
            for(U i=0;i<128;i++)
                tmp[i]=switches[i^(compiled->route[i]&step)];
            for(U i=0;i<128;i++) switches[i]=tmp[i];
        }
        for(U i=0;i<128;i++)
            assert(switches[i]==2*((mul*(i/2)+add)%64)+(i&1));
    }
    /* The final route is 63-i. Swap destinations 0 and 3 within
     * each block, causing a conflict in the first pair of lanes. */
    for(U i=0;i<192;i+=64) for(U j=0;j<3;j++) {
        proj.rows[bh_channel(i)].pairs[j].column=bh_channel(64*j+60);
        proj.rows[bh_channel(i+3)].pairs[j].column=bh_channel(64*j+63);
    }
    assert(!bh_project_plan(&proj.s,compiled));
    for(U i=0;i<192;i+=64) for(U j=0;j<3;j++) {
        proj.rows[bh_channel(i)].pairs[j].column=bh_channel(64*j+63);
        proj.rows[bh_channel(i+3)].pairs[j].column=bh_channel(64*j+60);
    }
    assert(bh_project_plan(&proj.s,compiled));
    proj.rows[50].pairs[2].half=bh_half(0.25f);
    assert(!bh_project_plan(&proj.s,compiled));
    proj.rows[50].pairs[2].half=bh_half(0.125f);
    proj.rows[0].pairs[3]=proj.rows[0].pairs[2];
    assert(!bh_project_plan(&proj.s,compiled));
    puts("PASS packed Q4_0 / LUT4 / bias + ReLU / sparse permutation + projection / lossless MM12 / 8 partitions");
}
