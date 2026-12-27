// SPDX-License-Identifier: BSD-2-Clause
#include "bh.h"

#ifdef __hexagon__
static float bh_sqrtf(float x) {
    if (x <= 0.0f) return 0.0f;
    union { float f; uint32_t u; } v = { x };
    v.u = 0x1fbd1df5u + (v.u >> 1);
    float y = v.f;
    y = 0.5f * (y + x / y);
    y = 0.5f * (y + x / y);
    y = 0.5f * (y + x / y);
    y = 0.5f * (y + x / y);
    return y;
}
static float bh_expf(float x) {
    if (x < -87.0f) return 0.0f;
    if (x > 88.0f) return 3.4028234e38f;
    /* Range reduction: exp(x) = 2^k * exp(r), |r| <= ln(2)/2 */
    const float inv_ln2 = 1.4426950408889634f;
    const float ln2_hi  = 0.693145751953125f;
    const float ln2_lo  = 1.428606765330187e-6f;
    float kf = x * inv_ln2;
    int k = (int)(kf + (kf >= 0.0f ? 0.5f : -0.5f));
    float r = (x - (float)k * ln2_hi) - (float)k * ln2_lo;
    float p = 1.0f + r * (1.0f + r * (0.5f + r * (0.16666667f + r * (0.041666668f + r * 0.008333334f))));
    union { float f; uint32_t u; } sc;
    int e = k + 127;
    if (e <= 0) return 0.0f;
    if (e >= 255) return 3.4028234e38f;
    sc.u = (uint32_t)e << 23;
    return p * sc.f;
}
static float bh_erff(float x) {
    /* Abramowitz & Stegun 7.1.26, max error < 1.5e-7 */
    float s = x < 0.0f ? -1.0f : 1.0f;
    float a = s * x;
    float t = 1.0f / (1.0f + 0.3275911f * a);
    float p = (((((1.061405429f * t - 1.453152027f) * t) + 1.421413741f) * t - 0.284496736f) * t + 0.254829592f) * t;
    return s * (1.0f - p * bh_expf(-a * a));
}
#define expf  bh_expf
#define sqrtf bh_sqrtf
#define erff  bh_erff
#else
#include <math.h>
#endif


#define cp __builtin_memcpy
#define INF __builtin_inff()

static U mn(U a,U b) { return a<b?a:b; }

#ifdef __HVX__
#include <hexagon_types.h>
#include <hexagon_protos.h>

typedef HVX_Vector V;
_Static_assert(sizeof(V)==128,"HVX128 required");

static inline V load128(const void *p)
{
    V v;
    cp(&v,p,128);
    return v;
}
#endif

#ifdef __HVX__
static inline void madd(V a, V b, V *x, V *y)
{
    HVX_VectorPair p=Q6_Wqf32_vmpy_VhfVhf(a,b);
    *x=Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_Vqf32Vsf(Q6_V_lo_W(p),*x));
    *y=Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_Vqf32Vsf(Q6_V_hi_W(p),*y));
}

static inline float reduce_fp32(V x,V y)
{
    x=Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_VsfVsf(x,y));
    for(int r=64;r>=4;r>>=1)
        x=Q6_Vsf_equals_Vqf32(
            Q6_Vqf32_vadd_VsfVsf(x,Q6_V_vror_VR(x,r)));
    float s;
    cp(&s,&x,4);
    return s;
}

/* vlut16 takes even and odd bytes to separate registers. Undo that
 * split so reduction follows the same FP32 lane order as dense MM. */
static inline void lut128(V ids,V table,const H *a,V *x,V *y)
{
    HVX_VectorPair h=Q6_Wh_vlut16_VbVhI(ids,table,0);
    HVX_VectorPair v=Q6_W_vshuff_VVR(Q6_V_hi_W(h),Q6_V_lo_W(h),-2);
    madd(load128(a),Q6_V_lo_W(v),x,y);
    madd(load128(a+64),Q6_V_hi_W(v),x,y);
}
#endif

/* One 16-entry FP16 palette per eight rows. Packed indices, low
 * nibble first, followed by the palettes in increasing group order. */
static void lut_tile(const H *a,const B *idx,const H *tab,U k,H *y)
{
#ifdef __HVX__
    V entries=Q6_V_vzero();
    cp(&entries,tab,32);
    V table=Q6_V_lo_W(Q6_Wuw_vunpack_Vuh(entries));
    V mask=Q6_V_vsplat_R(0x0f0f0f0f);
    // Reuse four aligned input vectors across two output rows while
    // preserving the unaligned path's FP32 accumulation order per lane.
    if (!(((uintptr_t)a|(uintptr_t)idx)&127U)) {
        const V *p=(const V *)idx;
        const V *v=(const V *)a;
        const U step=k/256;
        for (U r=0;r<8;r+=2,p+=2*step) {
            V x[2],h[2];
            for (U j=0;j<2;j++) x[j]=h[j]=Q6_V_vzero();
            for (U i=0;i<step;i++) {
                V x0=v[i*4],x1=v[i*4+1],x2=v[i*4+2],x3=v[i*4+3];
#pragma unroll
                for (U j=0;j<2;j++) {
                    V codes=p[i+j*step];
                    V lo=Q6_V_vand_VV(codes,mask);
                    V hi=Q6_V_vand_VV(Q6_Vuh_vlsr_VuhR(codes,4),mask);
                    HVX_VectorPair ids=Q6_W_vshuff_VVR(hi,lo,-1);
                    HVX_VectorPair l=Q6_Wh_vlut16_VbVhI(Q6_V_lo_W(ids),table,0);
                    HVX_VectorPair u=Q6_Wh_vlut16_VbVhI(Q6_V_hi_W(ids),table,0);
                    HVX_VectorPair vl=Q6_W_vshuff_VVR(Q6_V_hi_W(l),Q6_V_lo_W(l),-2);
                    HVX_VectorPair vu=Q6_W_vshuff_VVR(Q6_V_hi_W(u),Q6_V_lo_W(u),-2);
                    madd(x0,Q6_V_lo_W(vl),&x[j],&h[j]);
                    madd(x1,Q6_V_hi_W(vl),&x[j],&h[j]);
                    madd(x2,Q6_V_lo_W(vu),&x[j],&h[j]);
                    madd(x3,Q6_V_hi_W(vu),&x[j],&h[j]);
                }
            }
#pragma unroll
            for (U j=0;j<2;++j) y[r+j]=reduce_fp32(x[j],h[j]);
        }
        return;
    }
    for(U r=0;r<8;r++,idx+=k/2) {
        V x=Q6_V_vzero(),h=x;
        for(U i=0;i<k;i+=256) {
            V codes=load128(idx+i/2);
            V lo=Q6_V_vand_VV(codes,mask);
            V hi=Q6_V_vand_VV(Q6_Vuh_vlsr_VuhR(codes,4),mask);
            HVX_VectorPair ids=Q6_W_vshuff_VVR(hi,lo,-1);
            lut128(Q6_V_lo_W(ids),table,a+i,&x,&h);
            lut128(Q6_V_hi_W(ids),table,a+i+128,&x,&h);
        }
        y[r]=reduce_fp32(x,h);
    }
#else
    for(U r=0;r<8;r++,idx+=k/2) {
        float sum=0;
        for(U i=0;i<k;++i)
            sum+=(float)a[i]*(float)tab[(idx[i/2]>>((i&1)*4))&15];
        y[r]=sum;
    }
#endif
}

static float dot(const H *a,const H *b,U k)
{
    U i=0;
    float s=0;

#ifdef __HVX__
    if(k>=64) {
        V x=Q6_V_vzero();
        V y=x;

        for(;i+64<=k;i+=64)
            madd(load128(a+i),load128(b+i),&x,&y);
        s=reduce_fp32(x,y);
    }
#endif

    for(;i<k;i++)
        s+=(float)a[i]*(float)b[i];

    return s;
}

static float scale(const B *p)
{
    H h;
    cp(&h,p,2);
    return h;
}

/* At most eight output channels per tile. */
static void qtile(U op,U k,U dw,U nr,
                  const B *x,const B *w,float *y)
{
    U ax=op==I8?32:34;
    U bw=op==I8?32:op==Q4?18:34;
    U off=op==I8?0:2;

    for(U j=0;j<nr;j++) y[j]=0;

    for(U b=0;b<k/32;b++,x+=ax,w+=bw) {
        const int8_t *a=(const int8_t *)(x+off);
        float dx=off?scale(x):1;

#ifdef __HVX__
        B l[128],h[128],u[128],v[128];

        for(U j=0;j<8;j++) {
            const B *p=w+mn(j,nr-1)*dw+off;
            cp(l+16*j,p,16);

            if(op!=Q4)
                cp(h+16*j,p+16,16);

            cp(u+16*j,a,16);
            cp(v+16*j,a+16,16);
        }

        V lo=load128(l),hi;

        if(op==Q4) {
            V z=Q6_Vb_vsplat_R(8);

            hi=Q6_Vb_vsub_VbVb(
                Q6_Vub_vlsr_VubR(lo,4),z);

            lo=Q6_Vb_vsub_VbVb(
                Q6_V_vand_VV(
                    lo,Q6_Vb_vsplat_R(15)),z);
        } else {
            hi=load128(h);
        }

        V t=Q6_Vw_vrmpyacc_VwVbVb(
            Q6_Vw_vrmpy_VbVb(lo,load128(u)),
            hi,load128(v));

        t=Q6_Vw_vadd_VwVw(t,Q6_V_vror_VR(t,4));
        t=Q6_Vw_vadd_VwVw(t,Q6_V_vror_VR(t,8));

        int32_t sum[32];
        cp(sum,&t,128);
#endif

        for(U j=0;j<nr;j++) {
            const B *p=w+j*dw;

#ifdef __HVX__
            int z=sum[4*j];
#else
            int z=0;

            for(U i=0;i<32;i++) {
                int q=op==Q4
                    ? ((p[2+(i&15)] >>
                       (i>=16?4:0))&15)-8
                    : (int8_t)p[off+i];

                z+=a[i]*q;
            }
#endif

            y[j]+=z*dx*(off?scale(p):1);
        }
    }
}

int shape(Op d,Shape *z)
{
    U o=d.op,m=d.m,n=d.n,k=d.k;

    if(!o||o>Q4_TILE) return UNSUP;

    if(!k||k>8192||!m||m>65536||
       !n||n>65536||!__builtin_isfinite(d.a))
        return BAD;

    L a=2ull*m*k,b=0,c=a;
    *z=(Shape){0};

    if(o==Q4_TILE) {
        if(m!=1 || n%64 || k%32) return BAD;
        z->dx=k/32*sizeof(BhQ8Tile);
        z->dw=k/32*18;
        a=z->dx;
        b=(L)n*z->dw;
        c=4*n;
    }
    else if(o==MM12) {
        if(m!=1 || n%4 || k%64) return BAD;
        z->dx=2*k;
        z->dw=3*k/2;
        b=(L)n*z->dw;
        c=2*n;
    }
    else if(o==FUSED_MM) {
        if(d.r & ~(BH_BIAS|BH_RELU)) return BAD;
        z->dx=z->dw=2*k;
        b=2ull*n*(k+!!(d.r&BH_BIAS));
        c=2ull*m*n;
    }
    else if(o==LUT4) {
        if(n%8 || k%256) return BAD;
        z->dx=2*k;
        z->dw=k/2;
        b=(L)n*z->dw+4ull*n;
        c=2ull*m*n;
    }
    else if(o<=I8) {
        if(o>=Q4 && k%32) return BAD;

        z->dx=o<=MM32?2*k:o==I8?k:k/32*34;
        z->dw=o==Q4?k/32*18:z->dx;

        a=(L)m*z->dx;
        b=(L)n*z->dw;
        c=(o==MM?2ull:4ull)*m*n;
    }
    else if(o<=AVGP) {
        U h=d.ih,w=d.iw,r=d.r,s=d.s;
        U t=d.t,p=d.p;

        if(!h||!w||h>8192||w>8192||
           !r||!s||r>31||s>31||
           !t||t>8192||p>=r||p>=s||
           h+2*p<r||w+2*p<s||
           (o!=CONV&&n!=k))
            return BAD;

        z->oh=(h+2*p-r)/t+1;
        z->ow=(w+2*p-s)/t+1;

        a=2ull*h*w*k;
        b=o==CONV?2ull*n*r*s*k:0;
        c=2ull*z->oh*z->ow*n;
    }
    else if(o==LN||o==RMS) {
        if(!(d.a>0)) return BAD;
        b=(o==LN?4:2)*k;
    }
    else if(o==ADD||o==MUL) {
        b=a;
    }
    else if(o>=ATTN) {
        if(k>256||(o==CAUSAL&&m>n))
            return UNSUP;

        b=4ull*n*k;
    }

    if(a>LIMIT||b>LIMIT||c>LIMIT)
        return UNSUP;

    z->xb=(U)a;
    z->wb=(U)b;
    z->yb=(U)c;
    return 0;
}

static int row(Op d,const H *x,const H *w,H *y)
{
    U k=d.k,o=d.op;
    float mu=0,s=0,mx=-INF;

    if(o==LN||o==RMS) {
        if(o==LN) {
            for(U i=0;i<k;i++)
                mu+=(float)x[i];
            mu/=k;
        }

        for(U i=0;i<k;i++) {
            float f=(float)x[i]-mu;
            s+=f*f;
        }

        s=1.0f/sqrtf(s/k+d.a);
    }

    if(o==SM) {
        for(U i=0;i<k;i++) {
            float f=x[i];

            if(f!=f||f==INF)
                return UNSUP;

            if(f>mx) mx=f;
        }

        if(mx!=-INF)
            for(U i=0;i<k;i++)
                s+=expf((float)x[i]-mx);
    }

    for(U i=0;i<k;i++) {
        float a=x[i];

        switch(o) {
        case LN:
            y[i]=(a-mu)*s*w[i]+w[k+i];
            break;
        case RMS:
            y[i]=a*s*w[i];
            break;
        case SM:
            y[i]=s?expf(a-mx)/s:0;
            break;
        case SILU:
            y[i]=a/(1.0f+expf(-a));
            break;
        case GELU:
            y[i]=0.5f*a*
                (1.0f+erff(0.7071067811865475f*a));
            break;
        case RELU:
            y[i]=a<0?0:a;
            break;
        case ADD:
            y[i]=a+w[i];
            break;
        case MUL:
            y[i]=a*w[i];
            break;
        default:
            return UNSUP;
        }
    }

    return 0;
}

static void spatial(Op d,Shape z,U i,
                    const H *x,const H *w,H *y)
{
    U k=d.k;

    for(U j=0;j<d.n;j++) {
        float a=d.op==MAXP?-INF:0;
        U count=0;

        for(U r=0;r<d.r;r++)
        for(U s=0;s<d.s;s++) {
            U h=i/z.ow*d.t+r-d.p;
            U l=i%z.ow*d.t+s-d.p;

            if(h>=d.ih||l>=d.iw)
                continue;

            const H *p=x+(h*d.iw+l)*k;

            if(d.op==CONV) {
                const H *f=
                    w+((j*d.r+r)*d.s+s)*k;

                a+=dot(p,f,k);
            }
            else if(d.op==AVGP) {
                a+=p[j];
            }
            else if(p[j]>a) {
                a=p[j];
            }

            count++;
        }

        y[i*d.n+j]=d.op==AVGP?a/count:a;
    }
}

static int attn(Op d,U i,
                const H *q,const H *kv,H *y,B *v)
{
    U k=d.k,n=d.n,h=mn(16,d.m-i);

    H *kk=(H*)v;
    H *vv=kk+64*256;
    float *out=(float*)(vv+64*256);

    float mx[16],den[16],score[64];

    for(U r=0;r<h;r++) {
        mx[r]=-INF;
        den[r]=0;

        for(U t=0;t<k;t++)
            out[r*k+t]=0;
    }

    for(U b=0;b<n;b+=64) {
        U l=mn(64,n-b);

        cp(kk,kv+b*k,2*l*k);
        cp(vv,kv+(n+b)*k,2*l*k);

        for(U r=0;r<h;r++) {
            U end=d.op==CAUSAL
                ? n-d.m+i+r+1 : n;

            if(b>=end) continue;

            U len=mn(l,end-b);
            float m=mx[r];
            float *a=out+r*k;

            for(U j=0;j<len;j++) {
                float s=d.a*
                    dot(q+(i+r)*k,kk+j*k,k);

                if(!__builtin_isfinite(s))
                    return UNSUP;

                score[j]=s;
                if(s>m) m=s;
            }

            float f=den[r]?expf(mx[r]-m):0;

            den[r]*=f;
            mx[r]=m;

            for(U t=0;t<k;t++)
                a[t]*=f;

            for(U j=0;j<len;j++) {
                float e=expf(score[j]-m);
                den[r]+=e;

                for(U t=0;t<k;t++)
                    a[t]+=e*vv[j*k+t];
            }
        }
    }

    for(U r=0;r<h;r++)
    for(U t=0;t<k;t++)
        y[(i+r)*k+t]=out[r*k+t]/den[r];

    return 0;
}

typedef struct {
    U next;
    volatile U ctrl;
    U src,dst;
} Desc;

_Static_assert(sizeof(Desc)==16,"DMA descriptor");

static void start(Desc *q,B *v,
                  const B *src,U len)
{
#ifdef BH_DMA
    q->next=0;
    q->src=(U)(uintptr_t)src;
    q->dst=(U)(uintptr_t)v;

    /* 1D, src/dst bypass, done=0. */
    q->ctrl=len|(3u<<28);

    __atomic_thread_fence(__ATOMIC_RELEASE);
    Q6_dmstart_A(q);
#else
    (void)q;

#ifdef __HVX__
    if(len>=128)
        Q6_l2fetch_AP(
            (void*)src,
            (128ull<<32)|
            (128ull<<16)|
            (len/128));
#endif

    cp(v,src,len);
#endif
}

static int finish(Desc *q)
{
#ifdef BH_DMA
    (void)Q6_R_dmwait();
    __atomic_thread_fence(__ATOMIC_ACQUIRE);

    return (q->ctrl>>31)?0:1;
#else
    (void)q;
    return 0;
#endif
}

static inline void store_mm(Op d,const H *w,B *dst,U i,U c,float f)
{
    if(d.op==MM32) {
        ((float*)dst)[i*d.n+c]=f;
        return;
    }
    if(d.op==FUSED_MM) {
        if(d.r & BH_BIAS) f+=(float)w[d.n*d.k+c];
        if((d.r & BH_RELU) && f<0) f=0;
    }
    ((H*)dst)[i*d.n+c]=f;
}

/* A 64 x 64 FP16 tile transpose. One shuffle interleaves pairs of
 * adjacent rows. Six stages exchange all row bits with column bits. */
#ifdef __HVX__
static void transpose64(const V *src,U ss,V *dst,U ds,V *tmp)
{
    for(U step=0;step<6;++step) {
        V *out=step==5 ? dst : tmp+64*(step&1);
        U stride=step==5 ? ds : 1;
        for(U i=0;i<32;++i) {
            HVX_VectorPair v=Q6_W_vshuff_VVR(src[(2*i+1)*ss],src[2*i*ss],-2);
            out[i*stride]=Q6_V_lo_W(v);
            out[(i+32)*stride]=Q6_V_hi_W(v);
        }
        src=out;
        ss=1;
    }
}
#endif

int bh_sparse_check(const BhSparse *s, U nw, U nx, U ny)
{
    if (!s || nw<sizeof(*s) || !s->layers || s->layers>BH_LAYERS ||
        !s->k || s->k>BH_COLS || (s->k%64) || nx<s->k*BH_LINE) return BAD;
    U k=s->k, rem=(nw-sizeof(*s))/sizeof(BhRow);
    const BhRow *row=(const BhRow *)(s+1);
    for(U i=0;i<s->layers;i++) {
        U n=s->n[i];
        if(!n || n>BH_COLS || (n%64) || n>rem) return BAD;
        for(U j=0;j<n;j++,row++) {
            if(row->count>BH_DEGREE) return BAD;
            for(U t=0;t<row->count;t++)
                if(row->pairs[t].column>=k) return BAD;
        }
        k=n;
        rem-=n;
    }
    return ny<k*BH_LINE ? BAD : 0;
}

/* Factor a diagonal plus a shared permuted projection across 64-column
 * blocks. Check every edge and bias once per stream. Outputs of a block
 * share the same projection, so the intermediate rows stay in HVX. */
int bh_project_plan(const BhSparse *s, BhProject *p)
{
    U blocks=s->k/64;
    const BhRow *rows=(const BhRow *)(s+1);
    if (!blocks || blocks>=BH_DEGREE || s->k%64 || s->layers>BH_LAYERS) return 0;
    for(U i=0;i<s->layers;i++) {
        if(!s->n[i] || s->n[i]%64 || s->n[i]>blocks*64) return 0;
        BhProject *l=p+i;
        l->in=blocks;
        l->out=s->n[i]/64;
        l->relu=(s->relu>>i)&1;
        l->bias=rows[0].bias;
        B perm[64];
        for(U j=0;j<s->n[i];j++) {
            const BhRow *r=rows+bh_channel(j);
            if(r->count!=blocks+1 || r->bias!=l->bias) return 0;
            U seen=0, lane=64, diagonal=0;
            for(U k=0;k<r->count;k++) {
                U c=bh_channel(r->pairs[k].column);
                U h=r->pairs[k].half;
                if(c==j) {
                    diagonal++;
                    if(!j) l->diag=h;
                    if(l->diag!=h) return 0;
                } else {
                    if(c>=blocks*64) return 0;
                    if(!j && !seen) l->weight=h;
                    if(l->weight!=h) return 0;
                    if(lane==64) lane=c%64;
                    if(lane!=c%64) return 0;
                    seen |= 1U<<(c/64);
                }
            }
            if(diagonal!=1 || seen!=(1U<<blocks)-1 || lane>=64) return 0;
            if(j<64) perm[j]=(B)lane;
            else if(perm[j%64]!=lane) return 0;
        }
        // Trace each destination backwards through the byte switches.
        // A conflicting stage needs the regular transpose path instead.
        for(U j=0;j<128;j++) l->route[j]=0;
        for(U d=1;d<=64;d*=2) {
            L used=0;
            for(U j=0;j<64;j++) {
                U v=(j&~(d-1))|(perm[j]&(d-1));
                if(used&(1ULL<<v)) return 0;
                used |= 1ULL<<v;
                if((j^perm[j])&d) {
                    l->route[v*2] |= (B)(d*2);
                    l->route[v*2+1] |= (B)(d*2);
                }
            }
        }
        rows+=s->n[i];
        blocks=l->out;
    }
    return s->layers!=0;
}

#ifdef __HVX__
static inline V project_half(V lo,V hi,U relu)
{
    V z=Q6_V_vzero();
    V h=Q6_Vhf_equals_Wqf32(Q6_W_vcombine_VV(
        Q6_Vqf32_vadd_VsfVsf(hi,z),Q6_Vqf32_vadd_VsfVsf(lo,z)));
    return relu ? Q6_Vh_vmax_VhVh(h,z) : h;
}
void bh_project_run(const BhProject *p,U layers,const H *x,H *y,B *scratch)
{
    const V *src=(const V *)x;
    V *dst=(V *)y, *a=(V *)scratch;
    if(p->in==4 && p[layers-1].in==4) {
        for(U m=0;m<BH_BATCH;m++) {
            V a0=src[0],a1=src[1],a2=src[2],a3=src[3];
            src+=4;
            for(U i=0;i<layers;i++) {
                const BhProject *l=p+i;
                V route=*(const V *)l->route;
                V w=Q6_Vh_vsplat_R(l->weight),d=Q6_Vh_vsplat_R(l->diag);
                U bits;
                cp(&bits,&l->bias,4);
                V lo=Q6_V_vsplat_R(bits),hi=lo;
                madd(Q6_V_vdelta_VV(a0,route),w,&lo,&hi);
                madd(Q6_V_vdelta_VV(a1,route),w,&lo,&hi);
                madd(Q6_V_vdelta_VV(a2,route),w,&lo,&hi);
                madd(Q6_V_vdelta_VV(a3,route),w,&lo,&hi);
                V u0=lo,v0=hi,u1=lo,v1=hi,u2=lo,v2=hi,u3=lo,v3=hi;
                madd(a0,d,&u0,&v0); madd(a1,d,&u1,&v1);
                madd(a2,d,&u2,&v2); madd(a3,d,&u3,&v3);
                a0=project_half(u0,v0,l->relu);
                a1=project_half(u1,v1,l->relu);
                a2=project_half(u2,v2,l->relu);
                a3=project_half(u3,v3,l->relu);
            }
            U n=p[layers-1].out;
            *dst++=a0;
            if(n>1) *dst++=a1;
            if(n>2) *dst++=a2;
            if(n>3) *dst++=a3;
        }
        return;
    }
    for(U m=0;m<BH_BATCH;m++) {
        for(U j=0;j<p->in;j++) a[j]=*src++;
        for(U i=0;i<layers;i++) {
            const BhProject *l=p+i;
            V route=*(const V *)l->route;
            V w=Q6_Vh_vsplat_R(l->weight);
            U bits;
            cp(&bits,&l->bias,4);
            V lo=Q6_V_vsplat_R(bits),hi=lo;
            for(U k=0;k<l->in;k++)
                madd(Q6_V_vdelta_VV(a[k],route),w,&lo,&hi);
            V d=Q6_Vh_vsplat_R(l->diag);
            for(U j=0;j<l->out;j++) {
                V u=lo,v=hi;
                madd(a[j],d,&u,&v);
                a[j]=project_half(u,v,l->relu);
            }
        }
        for(U j=0;j<p[layers-1].out;j++) *dst++=a[j];
    }
}
#endif

int bh_sparse_run(const BhSparse *s, const H *x, H *y, B *scratch)
{
    const BhRow *rows=(const BhRow *)(s+1);
    U k=s->k;
#ifdef __HVX__
    V *a=(V *)scratch, *b=a+BH_COLS, *tmp=b+BH_COLS;
    for(U t=0;t<k;t+=64)
        transpose64((const V *)x+t/64,k/64,a+t,1,tmp);
    for(U i=0;i<s->layers;i++) {
        const U n=s->n[i];
        const U relu=s->relu&(1U<<i);
        for(U j=0;j<n;j++) {
            const BhRow *row=rows+j;
            U bits;
            cp(&bits,&row->bias,4);
            V bias=Q6_V_vsplat_R(bits);
            V lo=bias, hi=bias, zero=Q6_V_vzero();
            for(U t=0;t<row->count;t++) {
                V w=Q6_Vh_vsplat_R(row->pairs[t].half);
                madd(a[row->pairs[t].column],w,&lo,&hi);
            }
            V v=Q6_Vhf_equals_Wqf32(Q6_W_vcombine_VV(Q6_Vqf32_vadd_VsfVsf(hi,zero),Q6_Vqf32_vadd_VsfVsf(lo,zero)));
            b[j]=relu ? Q6_Vh_vmax_VhVh(v,Q6_V_vzero()) : v;
        }
        V *swap=a; a=b; b=swap; k=n; rows+=n;
    }
    for(U t=0;t<k;t+=64)
        transpose64(a+t,1,(V *)y+t/64,k/64,tmp);
#else
    const H *a=x;
    for(U i=0;i<s->layers;i++) {
        const U n=s->n[i];
        H *b=i+1==s->layers ? y : (H *)(scratch+(i&1)*BANK);
        for(U m=0;m<BH_BATCH;m++) for(U j=0;j<n;j++) {
            const BhRow *row=rows+bh_channel(j);
            float f=row->bias;
            for(U t=0;t<row->count;t++) {
                H w;
                cp(&w,&row->pairs[t].half,2);
                f+=(float)a[m*k+bh_channel(row->pairs[t].column)]*(float)w;
            }
            b[m*n+j]=((s->relu>>i)&1U) && f<0 ? 0 : f;
        }
        a=b; k=n; rows+=n;
    }
#endif
    return 0;
}

static int q4_tiles(Job j,U id,U nt)
{
    if ((uintptr_t)j.x&3U) return BAD;
    const BhQ8Tile *x=(const BhQ8Tile *)j.x;
    const U blocks=j.d.k/32;
    for (U t=id; t<j.d.n/64; t+=nt) {
        const B *tile=j.w+t*blocks*1152;
#ifdef __HVX__
        if ((uintptr_t)tile&127U) return BAD;
        const V *p=(const V *)tile;
        V a=Q6_V_vzero(), b=a, mask=Q6_Vb_vsplat_R(15);
        for (U k=0; k<blocks; ++k,p+=9) {
            if (!(k&7U) && k+8<blocks)
                Q6_l2fetch_AP((void *)(p+72),(128ull<<32)|(128ull<<16)|(9*mn(8,blocks-k-8)));
            V l=Q6_V_vsplat_R(x[k].correction), h=l;
            const U *q=x[k].words;
            for (U g=0; g<4; ++g) {
                V u=p[g], v=p[g+4];
                l=Q6_Vw_vrmpyacc_VwVubRb(l,Q6_V_vand_VV(u,mask),q[g]);
                h=Q6_Vw_vrmpyacc_VwVubRb(h,Q6_V_vand_VV(v,mask),q[g]);
                l=Q6_Vw_vrmpyacc_VwVubRb(l,Q6_Vub_vlsr_VubR(u,4),q[g+4]);
                h=Q6_Vw_vrmpyacc_VwVubRb(h,Q6_Vub_vlsr_VubR(v,4),q[g+4]);
            }
            HVX_VectorPair s=Q6_Wqf32_vmpy_VhfVhf(p[8],Q6_Vh_vsplat_R(x[k].scale));
            V lo=Q6_Vqf32_vmpy_VsfVsf(Q6_Vsf_equals_Vw(l),Q6_Vsf_equals_Vqf32(Q6_V_lo_W(s)));
            V hi=Q6_Vqf32_vmpy_VsfVsf(Q6_Vsf_equals_Vw(h),Q6_Vsf_equals_Vqf32(Q6_V_hi_W(s)));
            a=Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_Vqf32Vsf(lo,a));
            b=Q6_Vsf_equals_Vqf32(Q6_Vqf32_vadd_Vqf32Vsf(hi,b));
        }
        cp(j.y+t*256,&a,128);
        cp(j.y+t*256+128,&b,128);
#else
        for (U r=0; r<64; ++r) {
            float sum=0;
            for (U k=0; k<blocks; ++k) {
                const B *p=tile+k*1152;
                const int8_t *q=(const int8_t *)x[k].words;
                int dot=x[k].correction;
                for (U i=0; i<16; ++i) {
                    B v=p[512*(r/32)+128*(i/4)+4*(r%32)+i%4];
                    dot+=(v&15)*q[i]+(v>>4)*q[i+16];
                }
                sum+=dot*scale((const B *)&x[k].scale)*scale(p+1024+4*(r%32)+2*(r/32));
            }
            cp(j.y+t*256+r*4,&sum,4);
        }
#endif
    }
    return 0;
}

int run(Job j,U id,U nt,B *v)
{
    Op d=j.d;
    Shape z=j.z;

    const H *x=(const H*)j.x;
    const H *w=(const H*)j.w;
    H *y=(H*)j.y;

    if(d.op==Q4_TILE) return q4_tiles(j,id,nt);
    if(d.op==MM12) {
        U row=z.dw;
#ifdef __HVX__
        if (((uintptr_t)x | (uintptr_t)w) & 127U) return BAD;
        for(U t=8*id;t<d.n;t+=8*nt) {
            U next=t+8*nt;
            if(next<d.n)
                Q6_l2fetch_AP((void*)(j.w+next*row),
                    (128ull<<32)|(128ull<<16)|(mn(8,d.n-next)*row/128));
            for(U c=t;c<mn(t+8,d.n);c+=4) {
                V a0=Q6_V_vzero(),b0=a0,a1=a0,b1=a0,a2=a0,b2=a0,a3=a0,b3=a0;
                const V *p=(const V *)(j.w+c*row);
                const V *q=(const V *)x;
                V mask=Q6_V_vsplat_R(0xbff8bff8);
                for(U k=0;k<d.k/64;k++,p+=3) {
                    V u=q[k];
                    HVX_VectorPair a=Q6_W_vshuff_VVR(p[0],p[2],-1);
                    HVX_VectorPair b=Q6_W_vshuff_VVR(p[1],Q6_Vh_vasl_VhR(p[2],4),-1);
#define UNP(v) Q6_V_vand_VV(Q6_Vh_vasr_VhR((v),1),mask)
                    madd(u,UNP(Q6_V_lo_W(a)),&a0,&b0);
                    madd(u,UNP(Q6_V_hi_W(a)),&a1,&b1);
                    madd(u,UNP(Q6_V_lo_W(b)),&a2,&b2);
                    madd(u,UNP(Q6_V_hi_W(b)),&a3,&b3);
#undef UNP
                }
                store_mm(d,w,j.y,0,c+0,reduce_fp32(a0,b0)*.125f);
                store_mm(d,w,j.y,0,c+1,reduce_fp32(a1,b1)*.125f);
                store_mm(d,w,j.y,0,c+2,reduce_fp32(a2,b2)*.125f);
                store_mm(d,w,j.y,0,c+3,reduce_fp32(a3,b3)*.125f);
            }
        }
#else
        for(U t=8*id;t<d.n;t+=8*nt) for(U r=t;r<mn(t+8,d.n);r++) {
            const B *base=j.w+(r&~3U)*row;
            float f=0;
            for(U i=0;i<d.k;++i) {
                const B *p=base+384*(i/64)+64*(r&1)+(i&63);
                U high=p[(r&2)?128:0], low=(r&2)?p[256]<<4:p[256];
                U h=((high&128)<<8)|((high&127)<<7)|((low&240)>>1);
                union { uint16_t bits; H half; } val={(uint16_t)h};
                f+=(float)val.half*(float)x[i];
            }
            store_mm(d,w,j.y,0,r,f*0.125f);
        }
#endif
        return 0;
    }
    if(d.op==LUT4) {
        const H *pal=(const H *)(j.w+d.n*z.dw);
        for(U c=8*id;c<d.n;c+=8*nt) {
#ifdef __HVX__
            const U next=c+8*nt;
            if (next<d.n)
                Q6_l2fetch_AP((void *)(j.w+next*z.dw),(128ull<<32)|(128ull<<16)|(8*z.dw/128));
#endif
            for(U i=0;i<d.m;i++)
                lut_tile(x+i*d.k,j.w+c*z.dw,pal+2*c,d.k,y+i*d.n+c);
        }
        return 0;
    }
    /* RPC weights are already mapped. Do not bounce each row through
     * scratch in system memory when there is no VTCM DMA transfer. */
    if(d.op==FUSED_MM
#if defined(__HVX__) && !defined(BH_DMA)
        || d.op<=MM32
#endif
    ) {
        for(U c=8*id;c<d.n;c+=8*nt) {
#ifdef __HVX__
            U next=c+8*nt;
            if(next<d.n && z.dw>=128)
                Q6_l2fetch_AP((void*)(j.w+next*z.dw),
                    (128ull<<32)|(128ull<<16)|(mn(8,d.n-next)*z.dw/128));
#endif
            for(U i=0;i<d.m;i++) {
                U t=c, end=mn(c+8,d.n);
#ifdef __HVX__
                /* Share one input vector across four output channels. */
                if(!(d.k%64) && !(((uintptr_t)x | (uintptr_t)w) & 127U))
                for(;t+4<=end;t+=4) {
                    V a0=Q6_V_vzero(),b0=a0,a1=a0,b1=a0,a2=a0,b2=a0,a3=a0,b3=a0;
                    const U stride=d.k/64;
                    const V *p=(const V *)(w+t*d.k);
                    const V *q=(const V *)(x+i*d.k);
                    for(U k=0;k<stride;k++) {
                        V u=q[k];
                        madd(u,p[k],&a0,&b0);
                        madd(u,p[stride+k],&a1,&b1);
                        madd(u,p[2*stride+k],&a2,&b2);
                        madd(u,p[3*stride+k],&a3,&b3);
                    }
                    store_mm(d,w,j.y,i,t+0,reduce_fp32(a0,b0));
                    store_mm(d,w,j.y,i,t+1,reduce_fp32(a1,b1));
                    store_mm(d,w,j.y,i,t+2,reduce_fp32(a2,b2));
                    store_mm(d,w,j.y,i,t+3,reduce_fp32(a3,b3));
                }
#endif
                for(;t<end;t++)
                    store_mm(d,w,j.y,i,t,dot(x+i*d.k,w+t*d.k,d.k));
            }
        }
        return 0;
    }
    if(d.op<=I8) {
        U step=8*nt;
        U c=8*id;
        U bank=0;

        if(c>=d.n) return 0;

        Desc q __attribute__((aligned(128)));

        start(&q,v,j.w+c*z.dw,
              mn(8,d.n-c)*z.dw);

        for(;c<d.n;c+=step,bank^=BANK) {
            if(finish(&q)) return 1;

            U next=c+step;
            U nr=mn(8,d.n-c);

            if(next<d.n)
                start(&q,v+(bank^BANK),
                      j.w+next*z.dw,
                      mn(8,d.n-next)*z.dw);

            for(U i=0;i<d.m;i++) {
                U ix=i*d.n+c;

                if(d.op<=MM32) {
                    for(U t=0;t<nr;t++) {
                        float f=dot(
                            x+i*d.k,
                            (const H*)(v+bank)+t*d.k,
                            d.k);

                        if(d.op==MM)
                            y[ix+t]=f;
                        else
                            ((float*)j.y)[ix+t]=f;
                    }
                }
                else {
                    float a[8];

                    qtile(d.op,d.k,z.dw,nr,
                          j.x+i*z.dx,v+bank,a);

                    for(U t=0;t<nr;t++)
                        ((float*)j.y)[ix+t]=
                            d.op==I8?a[t]*d.a:a[t];
                }
            }
        }
    }
    else if(d.op<=AVGP) {
        for(U i=id;i<z.oh*z.ow;i+=nt)
            spatial(d,z,i,x,w,y);
    }
    else if(d.op>=ATTN) {
        for(U i=id*16;i<d.m;i+=nt*16)
            if(attn(d,i,x,w,y,v))
                return UNSUP;
    }
    else {
        for(U i=id;i<d.m;i+=nt) {
            U p=i*d.k;
            U off=(d.op==ADD||d.op==MUL)?p:0;

            if(row(d,x+p,w+off,y+p))
                return UNSUP;
        }
    }

    return 0;
}
