// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included in NativeLegacyDisplay. One built-in panel, no IOMFB ABI changes.
// An unchanged layer survives an update to another layer. Only the currently
// owned swap request holds an IOSurface. Legacy dpu-overlay=2/3 uses splash
// slots; R160 multi-layer (dpu-layers=4/5) uses ordinary DRAM staging slots
// persistently mapped into SMMU Zone 2 (zero conflict with external DP).
struct TbLayerSlot {
    IOBufferMemoryDescriptor *buf;
    uintptr_t va;
    uint32_t bytes;
    uint32_t iova;
};
struct TbLayerPool {
    TbLayerSlot slots[BALDUR_DPU_INT_SLOTS_PER_LAYER];
    unsigned nextSlot;
    unsigned shownSlot;
    bool active;
    baldur_dpu_layer_req req;
};
struct TbPlane {
    IOMemoryMap *map;
    IOTimerEventSource *timer;
    NativeLegacyDisplay *owner;
    const OriginalLegacySwapRequest *pending;
    baldur_dpu_overlay next;
    unsigned slot, submits, rejects, retries, flipsLeft, surfaces, cursorOnly;
    bool enabled, active, pulse, testNext, remove, advertised, verified, cursor;
    bool probe, cursorCaps;
    /* R160 multi-layer (up to 4 total layers: Layer 0 VIG0/1 + Layers 1..3) */
    IOBufferMemoryDescriptor *probeBuf;
    bool multiLayer, smmuAcquired;
    unsigned maxLayers;
    baldur_dpu_layer_caps caps;
    TbLayerPool pools[BALDUR_DPU_MAX_EXTRA_LAYERS];
    baldur_dpu_layer_req nextReqs[BALDUR_DPU_MAX_EXTRA_LAYERS];
    unsigned nextSlots[BALDUR_DPU_MAX_EXTRA_LAYERS];
    unsigned multiSubmits, multiOnlyExtra, multiRejects;
    /* R169: cursor-specific PFN fence + dedicated async DPU presentation worker */
    bool cursorFence, asyncCursor;
    IOWorkLoop *asyncLoop;
    IOInterruptEventSource *asyncRun;
    IOInterruptEventSource *asyncDone;
    const OriginalLegacySwapRequest *asyncReq;
    enum AsyncState : uint32_t { kAsyncIdle = 0, kAsyncQueued = 1, kAsyncRunning = 2, kAsyncDone = 3 };
    struct AsyncJob {
        volatile uint32_t state;
        uint32_t epoch;
        bool remove;
        int rc;
        baldur_dpu_layer_req reqs[BALDUR_DPU_MAX_EXTRA_LAYERS];
        unsigned slots[BALDUR_DPU_MAX_EXTRA_LAYERS];
    } job;
};
static TbPlane &tbPlane() { static TbPlane p={};return p; }
bool tbPlaneAsleep() const {
    return gPanelBlanked || __atomic_load_n(&native_legacy_panel_off,__ATOMIC_ACQUIRE);
}
static uint32_t tbPlaneWord(const OriginalLegacySwapRequest *r,unsigned offset) {
    uint32_t v;memcpy(&v,reinterpret_cast<const uint8_t *>(r)+offset,4);return v;
}
static bool tbPlaneOnlySecond(uint32_t mask) { return (mask&3u)==2u; }
static bool tbPlaneOnlyExtra(uint32_t mask) { return (mask&0xfu)!=0u && (mask&1u)==0u; }
static bool tbPlaneBgOnly(uint32_t u,uint32_t c,uint32_t bg) {
    return u==0x80000000U && c==0x80000000U && bg==0xff000000U;
}
// Explicit ARM64 PoC cache maintenance: XNU flush_dcache64() degrades to a bare
// dsb sy under __ARM_COHERENT_IO__, which leaves CPU-written cursor pixels in
// L1/L2 invisible to non-coherent DPU SMMU DMA. Always clean by CTR_EL0 stride.
static void tbCleanPoC(uintptr_t va,uint32_t bytes,bool invalidate) {
    if(!va || !bytes)return;
    uint64_t ctr=0;
    __asm__ volatile("mrs %0, ctr_el0":"=r"(ctr));
    uintptr_t step=uintptr_t(4u)<<((ctr>>16)&0xfu);
    if(step<64u)step=64u;
    const uintptr_t start=va & ~(step-1u);
    const uintptr_t end=va+bytes;
    __asm__ volatile("dsb ish" ::: "memory");
    if(invalidate) {
        for(uintptr_t p=start;p<end;p+=step)
            __asm__ volatile("dc civac, %0"::"r"(p):"memory");
    } else {
        for(uintptr_t p=start;p<end;p+=step)
            __asm__ volatile("dc cvac, %0"::"r"(p):"memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}
static bool tbPlaneHasUpdatedExtra(uint32_t mask,OSObject **s) {
    for(unsigned i=1u;i<4u;++i)if((mask&(1u<<i)) && s[i])return true;
    return false;
}
static OSObject *tbPlaneSurfaceAt(const OriginalLegacySwapRequest *r,unsigned layer) {
    OSObject *obj=nullptr;
    if(layer<4u)memcpy(&obj,reinterpret_cast<const uint8_t *>(r)+kRequestSurfaces+layer*sizeof(obj),sizeof(obj));
    return obj;
}
static OSObject *tbPlaneSurface(const OriginalLegacySwapRequest *r) { return tbPlaneSurfaceAt(r,1u); }

void tbPublishLayersCount(unsigned maxLayers,bool cursor=false) {
    auto &p=tbPlane();
    const bool multi=maxLayers>=2u;
    OSDictionary *layers=OSDictionary::withCapacity(2);
    OSNumber *count=OSNumber::withNumber(multi?uint64_t(maxLayers):1ULL,32);
    bool ok=layers && count && layers->setObject("MaxNumLayers",count);
    if(multi) {
        /* macOS 27 (26C5035r) QuartzCore IOMFBDisplay checks IsVirtualDevice and
         * reads top-level "CursorPlane" to bind hardware cursor swaps. Without it
         * cursor_layer stays 0, misrouting 128x128 cursors onto Layer 0 (invisible
         * cursor + screen-blank flicker on cursor hide). Bind cursor to Layer 1! */
        ok=ok && setProperty("CursorPlane",1ULL,32);
        if(p.multiLayer) {
            /* Keep Layer 0 strictly full-frame (3040x1904); CursorPlane=1 routes
             * 128x128 BGRA cursors to Layer 1 (DMA4 / DMA0+1) cleanly without
             * hitting R38/R160b set_cursor_surface / Layer 0 partial stalls. */
            ok=ok && layers->setObject("FullFrameRequired",kOSBooleanTrue) &&
                setProperty("IOMFBRGBMultiPlaneSupportKey",kOSBooleanTrue);
        } else if(cursor) {
            ok=ok && layers->setObject("FullFrameRequired",kOSBooleanFalse) &&
                setProperty("IOMFBRGBMultiPlaneSupportKey",kOSBooleanTrue) &&
                setProperty("IOMFBRGBSupportsCursorOnSCLregionKey",kOSBooleanTrue);
        }
        ok=ok && setProperty("IOMFBDisableFlip",kOSBooleanTrue) && setProperty("SupportRelbufInfoCb",1ULL,32);
    } else if(p.owner==this) {
        removeProperty("CursorPlane");
        removeProperty("IOMFBDisableFlip");
        if(p.cursor || p.multiLayer) {
            removeProperty("IOMFBRGBMultiPlaneSupportKey");
            removeProperty("IOMFBRGBSupportsCursorOnSCLregionKey");
        }
    }
    // Publish the layer count last. Never accept a detached swap on partial setup.
    ok=ok && setProperty("IOMFBNumLayers",layers);
    OSSafeReleaseNULL(count);OSSafeReleaseNULL(layers);
    if(p.owner==this){
        p.advertised=multi && ok;
        p.cursorCaps=p.advertised && cursor && !p.multiLayer;
        if(p.advertised)p.maxLayers=maxLayers;
    }
    if(multi && !ok)tbPublishLayersCount(1u,false);
}
void tbPublishLayers(bool second,bool cursor=false) {
    tbPublishLayersCount(second?2u:1u,cursor);
}
void tbPlaneReport(const char *op) {
    auto &p=tbPlane();char diag[320]={};
    if(p.multiLayer) {
        baldur_dpu_format_layers(diag,sizeof diag);
        printf("BALDUR GopDisplay: layers %s max=%u latched=%u rejects=%u active=%u extra_only=%u %s\n",
               op,p.maxLayers,p.multiSubmits,p.multiRejects,(unsigned)p.active,p.multiOnlyExtra,diag);
        return;
    }
    baldur_dpu_format_overlay(diag,sizeof diag);
    printf("BALDUR GopDisplay: plane2 %s latched=%u rejects=%u active=%u surfaces=%u cursor_only=%u %s\n",
           op,p.submits,p.rejects,(unsigned)p.active,p.surfaces,p.cursorOnly,diag);
}
void tbLayersReleasePools() {
    auto &p=tbPlane();
    for(unsigned e=0;e<BALDUR_DPU_MAX_EXTRA_LAYERS;++e) {
        auto &pool=p.pools[e];
        for(unsigned s=0;s<BALDUR_DPU_INT_SLOTS_PER_LAYER;++s) {
            auto &sl=pool.slots[s];
            if(sl.iova) {
                baldur_dpu_int_slot_unmap(e+1u,s);
                sl.iova=0;
            }
            if(sl.buf) {
                sl.buf->complete(kIODirectionInOut);
                sl.buf->release();
                sl.buf=nullptr;
            }
            sl.va=0;sl.bytes=0;
        }
        pool.active=false;pool.shownSlot=~0u;pool.nextSlot=0;pool.req={};
    }
}
void tbPlaneDrop(bool timerFiring=false,bool hideOnly=false) {
    auto &p=tbPlane();if(p.owner!=this)return;
    p.pending=nullptr;p.flipsLeft=0;
    if(p.multiLayer) {
        if(p.active && !baldur_dpu_layers_disable()) {
            p.enabled=false;tbPublishLayersCount(1u,false);
            tbPlaneReport("restore-error");return;
        }
        p.active=false;
        for(unsigned e=0;e<BALDUR_DPU_MAX_EXTRA_LAYERS;++e) {
            p.pools[e].active=false;
            p.pools[e].shownSlot=~0u;
            p.pools[e].req={};
        }
        return;
    }
    // Hiding a cursor must not cancel the independent capability timeout.
    const bool keepProbe=hideOnly && p.probe && p.enabled && p.advertised && !tbPlaneAsleep();
    if(!keepProbe) {
        if(p.probe){p.probe=false;tbPublishLayers(false);}
        if(p.timer && !timerFiring)p.timer->cancelTimeout();
    }
    if(p.active && !baldur_dpu_overlay_disable()){
        p.enabled=p.probe=false;tbPublishLayers(false);
        if(p.timer && p.retries++<3)p.timer->setTimeoutMS(50);
        tbPlaneReport("restore-error");return;
    }
    p.active=p.pulse=false;p.retries=0;
}
static void tbEndTest(OSObject *owner,IOTimerEventSource *) {
    auto &p=tbPlane();
    if(p.owner!=owner || p.multiLayer)return;
    if(p.probe){
        p.owner->tbPlaneDrop(true);
        p.owner->tbPlaneReport("cursor-expired");
        return;
    }
    if(!p.pulse && !p.retries)return;
    const bool testing=p.pulse && p.enabled && !p.owner->tbPlaneAsleep();
    if(testing && p.flipsLeft && !p.pending) {
        if(!p.owner->tbPlaneCopy(nullptr,nullptr,true,false,p.flipsLeft & 1u) ||
           !baldur_dpu_overlay_present(&p.next)) {
            p.owner->tbPlaneFault();return;
        }
        p.slot^=1u;++p.submits;--p.flipsLeft;
        if(!p.flipsLeft)p.owner->tbPlaneReport("flip-complete");
        if(p.timer->setTimeoutMS(400)==kIOReturnSuccess)return;
    }
    const bool complete=testing && !p.flipsLeft;
    p.owner->tbPlaneDrop(true);
    if(!p.active){p.verified=complete;p.owner->tbPlaneReport("disabled");}
}
void tbPlaneStop() {
    auto &p=tbPlane();if(p.owner!=this)return;
    /* Drain any in-flight async cursor DPU commit before tearing down mappings. */
    for(unsigned w=0;w<60u && __atomic_load_n(&p.job.state,__ATOMIC_ACQUIRE)!=TbPlane::kAsyncIdle;++w) {
        IOSleep(1);
    }
    p.asyncReq=nullptr;
    if(p.asyncDone){if(auto *w=getWorkLoop())w->removeEventSource(p.asyncDone);OSSafeReleaseNULL(p.asyncDone);}
    if(p.asyncRun){if(p.asyncLoop)p.asyncLoop->removeEventSource(p.asyncRun);OSSafeReleaseNULL(p.asyncRun);}
    OSSafeReleaseNULL(p.asyncLoop);
    tbPlaneDrop();
    if(p.multiLayer && p.active){p.owner=nullptr;return;}
    if((p.multiLayer || p.smmuAcquired) && !p.active) {
        tbLayersReleasePools();
        if(p.smmuAcquired) {
            if(p.probeBuf){p.probeBuf->complete(kIODirectionInOut);p.probeBuf->release();p.probeBuf=nullptr;}
            baldur_dpu_int_smmu_release();
            p.smmuAcquired=false;
        }
    }
    if(p.timer){if(auto *w=getWorkLoop())w->removeEventSource(p.timer);OSSafeReleaseNULL(p.timer);}
    OSSafeReleaseNULL(p.map);p={};
}
static bool tbExtract4kPages(IOBufferMemoryDescriptor *buf,uint32_t bytes,uint64_t *pages,uint32_t maxPages,uint32_t *outCount) {
    if(!buf || !bytes || (bytes&0xfffu) || !pages || !outCount)return false;
    const uint32_t total=bytes>>12;
    if(total==0u || total>maxPages)return false;
    uint32_t n=0;
    for(IOByteCount off=0;off<bytes;) {
        IOByteCount segLen=0;
        const addr64_t pa=buf->getPhysicalSegment(off,&segLen,kIOMemoryMapperNone);
        if(!pa || !segLen || (pa&0xfffu) || (pa>>36)!=0ULL)return false;
        IOByteCount rem=bytes-off;
        if(segLen>rem)segLen=rem;
        if(segLen&0xfffu)return false;
        for(IOByteCount pOff=0;pOff<segLen;pOff+=0x1000u) {
            if(n>=total)return false;
            pages[n++]=pa+pOff;
        }
        off+=segLen;
    }
    if(n!=total)return false;
    *outCount=n;
    return true;
}
void tbProbeMultiLayers() {
    auto &p=tbPlane();
    if(p.owner!=this || !p.multiLayer || !p.enabled || !logicalPM || p.active || p.pending ||
       gPanelBlanked || __atomic_load_n(&native_legacy_panel_off,__ATOMIC_ACQUIRE))return;
    const uint32_t probeBytes=16u*0x1000u; /* 64 KiB transparent BGRA probe */
    auto *buf=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,kIODirectionInOut|kIOMemoryMapperNone,probeBytes,PAGE_SIZE);
    if(!buf || buf->prepare(kIODirectionInOut)!=kIOReturnSuccess) {
        if(buf)buf->release();
        p.enabled=false;tbPlaneReport("probe-alloc-fail");return;
    }
    void *va=buf->getBytesNoCopy();
    uint64_t pages[16]={};
    uint32_t pageCount=0;
    bool ok=false;
    if(va) {
        bzero(va,probeBytes);
        tbCleanPoC(reinterpret_cast<uintptr_t>(va),probeBytes,false);
        if(tbExtract4kPages(buf,probeBytes,pages,16u,&pageCount)) {
            ok=baldur_dpu_layers_probe_pipes(pages,pageCount);
        }
    }
    if(!ok && !baldur_dpu_layers_disable()) {
        p.enabled=false;p.active=p.smmuAcquired=true;p.probeBuf=buf;
        tbPublishLayersCount(1u,false);
        tbPlaneReport("probe-drop-wait");
        return;
    }
    buf->complete(kIODirectionInOut);
    buf->release();
    if(!ok || !baldur_dpu_layers_caps(&p.caps) || p.caps.max_layers<2u) {
        baldur_dpu_int_smmu_release();
        p.enabled=false;p.multiLayer=false;p.smmuAcquired=false;
        tbPublishLayersCount(1u,false);
        tbPlaneReport("probe-fallback-1");
        return;
    }
    p.verified=true;
    p.smmuAcquired=true;
    p.maxLayers=p.caps.max_layers;
    tbPublishLayersCount(p.maxLayers,false);
    tbPlaneReport(p.advertised?"multi-ready":"multi-unavailable");
}
// Run on the display gate before the board registers IOMobileFramebuffer.
// Repeat the R34 split-DMA latch and full route restore with transparent BGRA.
// A latch failure retains the normal fault, timeout and deferred drop paths.
void tbProbeCursor() {
    auto &p=tbPlane();
    if(p.owner!=this || !p.enabled || !p.timer || !logicalPM || p.active || p.pending ||
       gPanelBlanked || __atomic_load_n(&native_legacy_panel_off,__ATOMIC_ACQUIRE) ||
       !baldur_dpu_overlay_ready())return;
    if(!tbPlaneCopy(nullptr,nullptr,true,true) || !baldur_dpu_overlay_present(&p.next)) {
        tbPlaneFault();return;
    }
    p.slot^=1u;p.active=true;tbPlaneDrop();
    if(p.active || !p.enabled || !baldur_dpu_overlay_ready())return;
    p.verified=p.cursor=true;
    tbPublishLayers(true,true);
    tbPlaneReport(p.advertised?"cursor-ready":"cursor-unavailable");
}
void tbPlaneStart() {
    static_assert(BALDUR_DPU_OVERLAY_FIRST>=BALDUR_GOP_FB_PHYS+BALDUR_GOP_PANEL_HEIGHT*BALDUR_GOP_PANEL_STRIDE,"GOP overlap");
    static_assert(BALDUR_DPU_OVERLAY_FIRST+2*BALDUR_DPU_OVERLAY_SLOT_BYTES<=BALDUR_GOP_FB_PHYS+BALDUR_GOP_FB_APERTURE,"outside splash");
    auto &p=tbPlane();auto *wl=getWorkLoop();
    if(primary && !p.owner && p.multiLayer && p.active) {
        p.owner=this;tbPlaneStop();if(p.active){tbPublishLayersCount(1u,false);return;}
    }
    baldur_dpu_layer_caps caps={};
    if(!p.owner && wl && primary && tbLandscape && !tbHalfSize && fenceTimer && !tbGopConsoleKeep() &&
       baldur_dpu_layers_caps(&caps) && caps.max_layers>=2u) {
        p.owner=this;
        p.enabled=true;
        p.multiLayer=true;
        p.caps=caps;
        uint32_t cf=1u,ac=1u;
        (void)PE_parse_boot_argn("tb-cur-fence",&cf,sizeof(cf));
        (void)PE_parse_boot_argn("tb-plane-async",&ac,sizeof(ac));
        p.cursorFence=(cf!=0u);
        p.asyncCursor=false;
        if(ac!=0u) {
            p.asyncLoop=IOWorkLoop::workLoop();
            p.asyncRun=IOInterruptEventSource::interruptEventSource(
                this,OSMemberFunctionCast(IOInterruptEventAction,this,&NativeLegacyDisplay::tbPlaneAsyncWorker));
            p.asyncDone=IOInterruptEventSource::interruptEventSource(
                this,OSMemberFunctionCast(IOInterruptEventAction,this,&NativeLegacyDisplay::tbPlaneAsyncFinish));
            if(p.asyncLoop && p.asyncRun && p.asyncDone &&
               p.asyncLoop->addEventSource(p.asyncRun)==kIOReturnSuccess &&
               wl->addEventSource(p.asyncDone)==kIOReturnSuccess) {
                p.asyncRun->enable();
                p.asyncDone->enable();
                p.asyncCursor=true;
            } else {
                if(p.asyncDone){wl->removeEventSource(p.asyncDone);OSSafeReleaseNULL(p.asyncDone);}
                if(p.asyncRun){if(p.asyncLoop)p.asyncLoop->removeEventSource(p.asyncRun);OSSafeReleaseNULL(p.asyncRun);}
                OSSafeReleaseNULL(p.asyncLoop);
            }
        }
        for(unsigned e=0;e<BALDUR_DPU_MAX_EXTRA_LAYERS;++e) {
            p.pools[e].shownSlot=~0u;
            p.nextSlots[e]=~0u;
        }
        tbPublishLayersCount(1u,false);
        wl->runAction([](OSObject *o,void *,void *,void *,void *)->IOReturn {
            static_cast<NativeLegacyDisplay *>(o)->tbProbeMultiLayers();return kIOReturnSuccess;
        },this);
        return;
    }
    if(!p.owner && wl && primary && tbLandscape && !tbHalfSize && fenceTimer && !tbGopConsoleKeep() && baldur_dpu_overlay_ready()){
        const unsigned length=2*BALDUR_DPU_OVERLAY_SLOT_BYTES;
        auto *m=IOMemoryDescriptor::withPhysicalAddress(BALDUR_DPU_OVERLAY_FIRST,length,kIODirectionInOut);
        if(m){p.map=m->map(kIOMapAnywhere|kIOMapWriteCombineCache);m->release();}
        if(p.map && p.map->getVirtualAddress() && p.map->getLength()>=length && p.map->getPhysicalAddress()==BALDUR_DPU_OVERLAY_FIRST) {
            p.owner=this;p.enabled=true;
            p.timer=IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::tbEndTest);
            if(p.timer && wl->addEventSource(p.timer)!=kIOReturnSuccess)OSSafeReleaseNULL(p.timer);
        } else OSSafeReleaseNULL(p.map);
    }
    // Boot as a single surface. Enable detach only after a real latch and
    // detach cycle has succeeded on this panel and an explicit mode request.
    tbPublishLayers(false);
    if(primary)tbPlaneReport(p.enabled?"ready":"single");
    unsigned mode=0;
    if(wl && p.owner==this && PE_parse_boot_argn("dpu-overlay",&mode,sizeof(mode)) && mode==3)
        wl->runAction([](OSObject *o,void *,void *,void *,void *)->IOReturn {
            static_cast<NativeLegacyDisplay *>(o)->tbProbeCursor();return kIOReturnSuccess;
        },this);
}
struct TbGeometry { uint32_t src[4],dst[4],flip; IOMemoryDescriptor *mem; uint64_t base,pitch; bool hidden; };
// A hotspot can put the upper-left corner outside the logical display.
// Clip one-to-one pixels before rotation. Keep source and destination aligned.
static bool tbClipCursor(TbGeometry &g) {
    auto *a=g.src,*d=g.dst;
    if(!d[2] || !d[3]){g.hidden=true;return true;}
    if(!native_legacy_rect_in_bounds(a,16384,16384) || a[2]!=d[2] || a[3]!=d[3])return false;
    for(unsigned i=0;i<2;++i) {
        const int64_t pos=int32_t(d[i]),end=pos+d[i+2];
        const int64_t limit=i?BALDUR_GOP_PANEL_WIDTH:BALDUR_GOP_PANEL_HEIGHT;
        if(end<=0 || pos>=limit){g.hidden=true;return true;}
        const int64_t start=pos<0?0:pos;
        const int64_t stop=end>limit?limit:end;
        a[i]+=uint32_t((g.flip&(1u<<i))?end-stop:start-pos);d[i]=uint32_t(start);
        a[i+2]=d[i+2]=uint32_t(stop-start);
    }
    return true;
}
bool tbPlaneLayoutAt(const OriginalLegacySwapRequest *r,OSObject *s,unsigned layer,TbGeometry &g,uint32_t maxSlotBytes) {
    if(!s || layer<1u || layer>=4u || !s->metaCast("IOSurface") ||
       !nativeBgra(native_legacy_surface_format(s),native_legacy_surface_planes(s)) ||
       (tbPlaneWord(r,0x268+4u*layer)&4U))return false;
    // Same layer flags as the Caihong IOMFB frontend. Apply X/Y reflection
    // in logical surface coordinates, before panel rotation.
    g.flip=tbPlaneWord(r,0x268+4u*layer)&3U;
    auto *b=reinterpret_cast<const uint8_t *>(r);
    memcpy(g.src,b+kRequestRect0+16u*layer,16);memcpy(g.dst,b+kRequestRect1+16u*layer,16);
    auto *a=g.src,*d=g.dst;
    if(tbPlane().cursorCaps || tbPlane().multiLayer) {
        if(!tbClipCursor(g))return false;
        if(g.hidden)return true;
    }
    if(!native_legacy_rect_in_bounds(a,16384,16384) ||
       !native_legacy_rect_in_bounds(a,native_legacy_surface_width(s),native_legacy_surface_height(s)) ||
       !native_legacy_rect_in_bounds(d,BALDUR_GOP_PANEL_HEIGHT,BALDUR_GOP_PANEL_WIDTH) ||
       a[2]!=d[2] || a[3]!=d[3] ||
       uint64_t((d[3]*4u+63u)&~63u)*uint64_t(d[2])>maxSlotBytes)return false;
    g.mem=native_legacy_surface_descriptor(s);g.pitch=native_legacy_surface_stride(s);g.base=native_legacy_surface_base_offset(s);
    return g.mem && g.mem->metaCast("IOMemoryDescriptor") && !((g.base|g.pitch)&3u) && g.pitch<=0x40000 &&
        native_legacy_surface_bounds_bpp(a[0]+a[2],a[1]+a[3],4,g.pitch,native_legacy_surface_allocation(s),g.mem->getLength()) &&
        baldur_gop_plane_span(g.base,g.pitch,a[1]+a[3],g.mem->getLength(),nullptr,nullptr);
}
bool tbPlaneLayout(const OriginalLegacySwapRequest *r,OSObject *s,TbGeometry &g) {
    return tbPlaneLayoutAt(r,s,1u,g,BALDUR_DPU_OVERLAY_SLOT_BYTES);
}
void tbMakeRotatedLayerReq(const TbGeometry &g,uint32_t iova,baldur_dpu_layer_req &req) const {
    const auto *d=g.dst;
    const uint32_t stride=(d[3]*4u+63u)&~63u;
    req={};
    req.iova=iova;
    req.stride=stride;
    req.dst_x=tbFlipped?BALDUR_GOP_PANEL_WIDTH-d[1]-d[3]:d[1];
    req.dst_y=tbFlipped?d[0]:BALDUR_GOP_PANEL_HEIGHT-d[0]-d[2];
    req.width=d[3];
    req.height=d[2];
    req.blend_mode=0u;
    req.opaque_rgb=0u;
}
// IOMFB +4 is the completion mask, NOT a reliable disable bit.
// Bits outside updated layers may hold stale IDs; NEVER dereference s[i] unless (u & (1<<i))!
bool tbPlaneValidate(const OriginalLegacySwapRequest *r,OSObject **s) {
    auto &p=tbPlane();
    const uint32_t u=tbPlaneWord(r,kRequestMasks),c=tbPlaneWord(r,kRequestMasks+4);
    if(p.multiLayer) {
        const uint32_t bgColor=tbPlaneWord(r,kRequestMasks+8);
        const uint32_t opt0=tbPlaneWord(r,kRequestOptions),opt1=tbPlaneWord(r,kRequestOptions+4),opt2=tbPlaneWord(r,kRequestOptions+8);
        const uint32_t dimW=tbPlaneWord(r,kRequestDims),dimH=tbPlaneWord(r,kRequestDims+4);
        const bool anyExtraBit=(u&0xeu)!=0u;
        static unsigned diagSeen=0u,diagRej=0u;
        if(anyExtraBit && diagSeen<6u) {
            ++diagSeen;
            uint32_t d0[4]={},d1[4]={};
            auto *rb=reinterpret_cast<const uint8_t *>(r);
            memcpy(d0,rb+kRequestRect1,16);memcpy(d1,rb+kRequestRect1+16,16);
            printf("BALDUR GopDisplay: layers seen#%u u=%x c=%x bg=%x opt=%x/%x/%x s=%u/%u/%u/%u d0=%u,%u+%ux%u d1=%u,%u+%ux%u xf=%x/%x/%x/%x\n",
                   diagSeen,u,c,bgColor,opt0,opt1,opt2,s[0]?1u:0u,s[1]?1u:0u,s[2]?1u:0u,s[3]?1u:0u,
                   d0[0],d0[1],d0[2],d0[3],d1[0],d1[1],d1[2],d1[3],
                   tbPlaneWord(r,0x268),tbPlaneWord(r,0x26c),tbPlaneWord(r,0x270),tbPlaneWord(r,0x274));
        }
        if(!p.advertised || !p.enabled || p.owner!=this || !tbLandscape || tbHalfSize ||
           ((u&0x80000000U) ? bgColor!=0xff000000U : bgColor!=0U) ||
           ((u|c)&~0x8000000fu) || (c&~u) ||
           dimW!=BALDUR_GOP_PANEL_HEIGHT || dimH!=BALDUR_GOP_PANEL_WIDTH ||
           opt0 || opt1 || opt2) {
            if(anyExtraBit && diagRej<12u) {
                ++diagRej;
                printf("BALDUR GopDisplay: layers hdr-rej#%u u=%x c=%x bg=%x opt=%x/%x/%x s=%u/%u/%u/%u dim=%ux%u\n",
                       diagRej,u,c,bgColor,opt0,opt1,opt2,s[0]?1u:0u,s[1]?1u:0u,s[2]?1u:0u,s[3]?1u:0u,dimW,dimH);
            }
            return false;
        }
        /* Background-only pseudo-layer swap (0x80000000/0x80000000/0xff000000):
         * accept as zero-cost no-op so it never falls into full-screen blank. */
        if(tbPlaneBgOnly(u,c,bgColor)) {
            return true;
        }
        if(!(u&0xfu) || ((u&1u) && !s[0]) || (s[0] && !(u&1u) && !tbPlaneOnlyExtra(u))) {
            if(anyExtraBit && diagRej<12u) {
                ++diagRej;
                printf("BALDUR GopDisplay: layers mask-rej#%u u=%x c=%x s=%u/%u/%u/%u\n",
                       diagRej,u,c,s[0]?1u:0u,s[1]?1u:0u,s[2]?1u:0u,s[3]?1u:0u);
            }
            return false;
        }
        if((u&1u) && s[0]) {
            uint32_t d0[4]={};
            memcpy(d0,reinterpret_cast<const uint8_t *>(r)+kRequestRect1,16);
            if(d0[0]!=0u || d0[1]!=0u || d0[2]!=BALDUR_GOP_PANEL_HEIGHT || d0[3]!=BALDUR_GOP_PANEL_WIDTH) {
                if(diagRej<12u) {
                    ++diagRej;
                    printf("BALDUR GopDisplay: layers l0-partial-rej#%u u=%x d0=%u,%u+%ux%u\n",
                           diagRej,u,d0[0],d0[1],d0[2],d0[3]);
                }
                return false;
            }
        }
        const bool en=baldur_dpu_layers_enable_get()!=0 && !tbPlaneAsleep();
        if(!en) {
            /* Runtime A/B disable: allow pure primary swaps and explicit extra-layer clears;
             * reject any swap carrying an active extra surface so WindowServer composites single-layer. */
            for(unsigned i=1u;i<4u;++i) {
                if((u&(1u<<i)) && s[i])return false;
            }
            return (u&1u)!=0u || p.active;
        }
        baldur_dpu_layer_req cand[BALDUR_DPU_MAX_EXTRA_LAYERS]={};
        uint64_t transposePixels=0ULL;
        constexpr uint64_t kMaxLandscapePixels=1048576ULL; /* 1M px (~4 MiB, <1.1 ms CPU) */
        for(unsigned i=1u;i<4u;++i) {
            const unsigned e=i-1u;
            if(!(u&(1u<<i))) {
                if(p.pools[e].active)cand[e]=p.pools[e].req;
                continue;
            }
            if(!s[i])continue; /* explicit detach of layer i */
            if(i>=p.maxLayers) {
                if(p.multiRejects++<8u)printf("BALDUR GopDisplay: layers refused idx=%u>=max=%u\n",i,p.maxLayers);
                return false;
            }
            TbGeometry g={};
            if(!tbPlaneLayoutAt(r,s[i],i,g,BALDUR_DPU_INT_SLOT_BYTES)) {
                if(p.multiRejects++<8u)printf("BALDUR GopDisplay: layers refused i=%u fmt=%x mask=%x/%x src=%ux%u dst=%ux%u\n",
                    i,s[i]->metaCast("IOSurface")?native_legacy_surface_format(s[i]):0,u,c,g.src[2],g.src[3],g.dst[2],g.dst[3]);
                return false;
            }
            if(g.hidden)continue;
            transposePixels+=uint64_t(g.dst[2])*uint64_t(g.dst[3]);
            if(transposePixels>kMaxLandscapePixels) {
                if(p.multiRejects++<8u)printf("BALDUR GopDisplay: layers budget-fallback px=%llu\n",(unsigned long long)transposePixels);
                return false;
            }
            const uint32_t dummyIova=BALDUR_DPU_INT_SLOT_BASE+(i*BALDUR_DPU_INT_SLOTS_PER_LAYER)*BALDUR_DPU_INT_SLOT_BYTES;
            tbMakeRotatedLayerReq(g,dummyIova,cand[e]);
        }
        baldur_dpu_scene_plan plan={};
        if(!baldur_dpu_plan_layers(cand,BALDUR_DPU_MAX_EXTRA_LAYERS,p.caps.shared_lm,p.caps.dma4_ready,p.caps.int2_ready,&plan)) {
            if(p.multiRejects++<8u)printf("BALDUR GopDisplay: layers plan-fallback mask=%x\n",u);
            return false;
        }
        return true;
    }
    if(!p.advertised || !p.enabled || p.owner!=this || !tbLandscape || tbHalfSize || s[2] || s[3] ||
       ((u&0x80000000U) ? tbPlaneWord(r,kRequestMasks+8)!=0xff000000U : tbPlaneWord(r,kRequestMasks+8)!=0U) ||
       ((u|c)&~0x8000000fu) || (c&~u) || ((u&12u)&~c) || !(u&3u) ||
       (s[0] && !(u&1u) && !(p.cursorCaps && tbPlaneOnlySecond(u))) ||
       tbPlaneWord(r,kRequestDims)!=BALDUR_GOP_PANEL_HEIGHT || tbPlaneWord(r,kRequestDims+4)!=BALDUR_GOP_PANEL_WIDTH ||
       tbPlaneWord(r,kRequestOptions) || tbPlaneWord(r,kRequestOptions+4) || tbPlaneWord(r,kRequestOptions+8))return false;
    TbGeometry g={};
    // An unchanged slot can contain the previous ID, not an owned IOSurface.
    if(!(u&2u) || !s[1] || tbPlaneLayout(r,s[1],g))return true;
    if(!p.rejects++)printf("BALDUR GopDisplay: plane2 refused fmt=%x mask=%x/%x src=%ux%u dst=%ux%u\n",
        s[1]->metaCast("IOSurface")?native_legacy_surface_format(s[1]):0,u,c,g.src[2],g.src[3],g.dst[2],g.dst[3]);
    // Validation can run ahead of a previous swap's GPU completion. Reject
    // only this request. Withdrawing capabilities here would discard that
    // pending layer at commit, and prevent a later compatible request.
    // Explicit detach, probe expiry and hardware faults own the teardown.
    return false;
}
static uint32_t tbLayerBucketBytes(uint32_t need) {
    if(need<=256u*1024u)return 256u*1024u;
    if(need<=2u*1024u*1024u)return 2u*1024u*1024u;
    if(need<=8u*1024u*1024u)return 8u*1024u*1024u;
    return BALDUR_DPU_INT_SLOT_BYTES;
}
bool tbLayerEnsureSlot(unsigned layerIdx,unsigned slotIdx,uint32_t needBytes,TbLayerSlot *&outSlot) {
    auto &p=tbPlane();
    auto &sl=p.pools[layerIdx-1u].slots[slotIdx];
    const uint32_t want=tbLayerBucketBytes(needBytes);
    if(sl.buf && sl.iova && sl.bytes>=needBytes) {
        outSlot=&sl;
        return true;
    }
    if(sl.iova) {
        baldur_dpu_int_slot_unmap(layerIdx,slotIdx);
        sl.iova=0;
    }
    if(sl.buf) {
        sl.buf->complete(kIODirectionInOut);
        sl.buf->release();
        sl.buf=nullptr;
    }
    sl.va=0;sl.bytes=0;
    auto *buf=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,kIODirectionInOut|kIOMemoryMapperNone,want,PAGE_SIZE);
    if(!buf || buf->prepare(kIODirectionInOut)!=kIOReturnSuccess) {
        if(buf)buf->release();
        return false;
    }
    void *va=buf->getBytesNoCopy();
    const uint32_t maxPages=want>>12;
    auto *pages=static_cast<uint64_t *>(IOMallocData(maxPages*sizeof(uint64_t)));
    uint32_t pageCount=0;
    uint32_t iova=0;
    const bool ok=va && pages && tbExtract4kPages(buf,want,pages,maxPages,&pageCount) &&
                  baldur_dpu_int_slot_map(layerIdx,slotIdx,pages,pageCount,&iova);
    if(pages)IOFreeData(pages,maxPages*sizeof(uint64_t));
    if(!ok) {
        buf->complete(kIODirectionInOut);
        buf->release();
        return false;
    }
    sl.buf=buf;
    sl.va=reinterpret_cast<uintptr_t>(va);
    sl.bytes=want;
    sl.iova=iova;
    outSlot=&sl;
    return true;
}
bool tbLayerCopySlot(const OriginalLegacySwapRequest *r,OSObject *s,unsigned layerIdx,
                     baldur_dpu_layer_req &outReq,unsigned &outSlotIdx) {
    auto &p=tbPlane();
    outReq={};outSlotIdx=~0u;
    TbGeometry g={};
    if(!tbPlaneLayoutAt(r,s,layerIdx,g,BALDUR_DPU_INT_SLOT_BYTES))return false;
    if(g.hidden)return true;
    auto *m=tbMapSource(g.mem);
    if(!m || !m->getVirtualAddress() || m->getLength()<g.mem->getLength())return false;
    auto base=(uintptr_t)m->getVirtualAddress()+g.base+g.pitch*g.src[1];
    tbCleanPoC(base,(uint32_t)(g.pitch*g.src[3]),true);
    const uint32_t *src=reinterpret_cast<const uint32_t *>(base)+g.src[0];
    const auto *d=g.dst;
    const uint32_t stride=(d[3]*4u+63u)&~63u;
    const uint32_t needBytes=stride*d[2];
    auto &pool=p.pools[layerIdx-1u];
    unsigned slotIdx=pool.nextSlot%BALDUR_DPU_INT_SLOTS_PER_LAYER;
    if(slotIdx==pool.shownSlot)slotIdx=(slotIdx+1u)%BALDUR_DPU_INT_SLOTS_PER_LAYER;
    TbLayerSlot *sl=nullptr;
    if(!tbLayerEnsureSlot(layerIdx,slotIdx,needBytes,sl))return false;
    uint32_t *dst=reinterpret_cast<uint32_t *>(sl->va);
    const unsigned pitch=unsigned(g.pitch/4);
    for(unsigned y=0;y<d[3];y+=16)for(unsigned x=0;x<d[2];x+=16) {
        const unsigned w=d[2]-x<16?d[2]-x:16,h=d[3]-y<16?d[3]-y:16;
        for(unsigned i=x;i<x+w;++i) {
            auto *line=dst+(tbFlipped?i:d[2]-1-i)*(stride/4);
            const unsigned sx=(g.flip&1u)?d[2]-1-i:i;
            for(unsigned j=y;j<y+h;++j) {
                const unsigned sy=(g.flip&2u)?d[3]-1-j:j;
                line[tbFlipped?d[3]-1-j:j]=src[sy*pitch+sx];
            }
        }
    }
    tbCleanPoC(sl->va,needBytes,false);
    tbMakeRotatedLayerReq(g,sl->iova,outReq);
    outSlotIdx=slotIdx;
    return true;
}
// Transpose the detached surface only. Flip addresses never alias the active
// DMA slot. The source is no longer read after the swap completes.
bool tbPlaneCopy(const OriginalLegacySwapRequest *r,OSObject *s,bool test,bool transparent=false,bool invert=false) {
    auto &p=tbPlane();TbGeometry g={};
    p.remove=false;
    const uint32_t *src=nullptr;
    if(test) {
        g.dst[0]=1328;g.dst[1]=824;g.dst[2]=384;g.dst[3]=256;
    } else {
        if(!tbPlaneLayout(r,s,g))return false;
        if(g.hidden){p.remove=true;return true;}
        auto *m=tbMapSource(g.mem);
        if(!m || !m->getVirtualAddress() || m->getLength()<g.mem->getLength())return false;
        auto base=(uintptr_t)m->getVirtualAddress()+g.base+g.pitch*g.src[1];
        flush_dcache64((addr64_t)base,(unsigned)(g.pitch*g.src[3]),false);
        src=reinterpret_cast<const uint32_t *>(base)+g.src[0];
    }
    auto *d=g.dst;
    const unsigned stride=(d[3]*4+63)&~63u,offset=(p.slot^1u)*BALDUR_DPU_OVERLAY_SLOT_BYTES;
    uint32_t *dst=reinterpret_cast<uint32_t *>(p.map->getVirtualAddress()+offset);
    if(test) {
        volatile uint32_t *pixels=dst;
        for(unsigned j=0;j<d[2];j++)for(unsigned i=0;i<d[3];i++)
            pixels[j*(stride/4)+i]=transparent?0u:((j<192)!=invert?0xff00d0ffu:0xffff8500u);
    } else {
        const unsigned pitch=unsigned(g.pitch/4);
        for(unsigned y=0;y<d[3];y+=16)for(unsigned x=0;x<d[2];x+=16) {
            const unsigned w=d[2]-x<16?d[2]-x:16,h=d[3]-y<16?d[3]-y:16;
            for(unsigned i=x;i<x+w;++i) {
                auto *line=dst+(tbFlipped?i:d[2]-1-i)*(stride/4);
                const unsigned sx=(g.flip&1u)?d[2]-1-i:i;
                for(unsigned j=y;j<y+h;++j) {
                    const unsigned sy=(g.flip&2u)?d[3]-1-j:j;
                    line[tbFlipped?d[3]-1-j:j]=src[sy*pitch+sx];
                }
            }
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    p.next={uint32_t(BALDUR_DPU_OVERLAY_FIRST+offset),stride,0,0,
            tbFlipped?BALDUR_GOP_PANEL_WIDTH-d[1]-d[3]:d[1],
            tbFlipped?d[0]:BALDUR_GOP_PANEL_HEIGHT-d[0]-d[2],d[3],d[2]};
    return true;
}
void tbPlaneFault() {
    auto &p=tbPlane();p.pending=nullptr;p.enabled=false;
    tbPlaneReport("fallback");p.active=true;tbPlaneDrop();tbPublishLayersCount(1u,false);
}
static bool tbCursorSourceReady(const OriginalLegacySwapRequest *r,OSObject *s,NativeLegacyDisplay *self) {
    if(!&baldur_a840_frame_fence || !r || !s)return false;
    TbGeometry g={};
    if(!self->tbPlaneLayoutAt(r,s,1u,g,BALDUR_DPU_INT_SLOT_BYTES))return false;
    if(g.hidden)return true;
    const uint64_t len=g.mem ? g.mem->getLength() : 0ULL;
    if(!g.mem || !len || len>(256ULL*0x1000ULL))return false;
    uint32_t pfns[256];
    unsigned count=0u;
    for(IOByteCount off=0;off<len;) {
        IOByteCount segLen=0;
        const addr64_t pa=g.mem->getPhysicalSegment(off,&segLen,kIOMemoryMapperNone);
        if(!pa || !segLen || (pa&0xfffu) || (pa>>44)!=0ULL)return false;
        IOByteCount rem=len-off;
        if(segLen>rem)segLen=rem;
        for(IOByteCount pOff=0;pOff<segLen;pOff+=0x1000u) {
            if(count>=256u)return false;
            pfns[count++]=uint32_t((pa+pOff)>>12);
        }
        off+=segLen;
    }
    if(!count)return false;
    for(unsigned i=1u;i<count;++i) {
        const uint32_t key=pfns[i];
        unsigned j=i;
        while(j>0u && pfns[j-1u]>key){pfns[j]=pfns[j-1u];--j;}
        pfns[j]=key;
    }
    uint32_t target=0u,retired=0u,tail=0u;
    const int rc=baldur_a840_frame_fence(pfns,count,&target,&retired,&tail);
    return rc==2 && int32_t(retired-target)>=0;
}
void tbPublishLatchedMulti(const baldur_dpu_layer_req reqs[BALDUR_DPU_MAX_EXTRA_LAYERS],
                           const unsigned slots[BALDUR_DPU_MAX_EXTRA_LAYERS],
                           const OriginalLegacySwapRequest *r) {
    auto &p=tbPlane();
    bool anyActive=false;
    for(unsigned e=0;e<BALDUR_DPU_MAX_EXTRA_LAYERS;++e) {
        auto &pool=p.pools[e];
        if(reqs[e].width && reqs[e].height && reqs[e].iova) {
            pool.active=true;
            pool.req=reqs[e];
            if(slots[e]!=~0u) {
                pool.shownSlot=slots[e];
                pool.nextSlot=(slots[e]+1u)%BALDUR_DPU_INT_SLOTS_PER_LAYER;
            }
            anyActive=true;
        } else {
            pool.active=false;
            pool.shownSlot=~0u;
            pool.req={};
        }
    }
    p.active=anyActive;
    p.multiSubmits++;
    const bool onlyExtra=r && tbPlaneOnlyExtra(tbPlaneWord(r,kRequestMasks));
    if(onlyExtra)p.multiOnlyExtra++;
    if(p.multiSubmits<=3u || !(p.multiSubmits%240u) || (onlyExtra && p.multiOnlyExtra==1u)) {
        tbPlaneReport(onlyExtra?"extra-only":"surface");
    }
}
void tbPlaneAsyncWorker(IOInterruptEventSource *,int) {
    auto &p=tbPlane();
    uint32_t exp=TbPlane::kAsyncQueued;
    if(!__atomic_compare_exchange_n(&p.job.state,&exp,TbPlane::kAsyncRunning,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))
        return;
    const uint32_t curEp=baldur_dpu_panel_epoch();
    if(!p.job.epoch || curEp!=p.job.epoch) {
        p.job.rc=0;
    } else if(p.job.remove) {
        p.job.rc=baldur_dpu_layers_disable() ? 0 : -1;
    } else {
        p.job.rc=baldur_dpu_layers_try_present(p.job.reqs,BALDUR_DPU_MAX_EXTRA_LAYERS);
    }
    __atomic_store_n(&p.job.state,TbPlane::kAsyncDone,__ATOMIC_RELEASE);
    if(p.asyncDone)p.asyncDone->interruptOccurred(nullptr,nullptr,0);
}
void tbPlaneAsyncFinish(IOInterruptEventSource *,int) {
    auto &p=tbPlane();
    if(p.owner!=this)return;
    if(__atomic_load_n(&p.job.state,__ATOMIC_ACQUIRE)!=TbPlane::kAsyncDone)return;
    const OriginalLegacySwapRequest *doneReq=p.asyncReq;
    const int rc=p.job.rc;
    baldur_dpu_layer_req reqs[BALDUR_DPU_MAX_EXTRA_LAYERS];
    unsigned slots[BALDUR_DPU_MAX_EXTRA_LAYERS];
    memcpy(reqs,p.job.reqs,sizeof(reqs));
    memcpy(slots,p.job.slots,sizeof(slots));
    p.asyncReq=nullptr;
    if(p.pending==doneReq)p.pending=nullptr;
    for(unsigned e=0;e<BALDUR_DPU_MAX_EXTRA_LAYERS;++e)p.nextSlots[e]=~0u;
    __atomic_store_n(&p.job.state,TbPlane::kAsyncIdle,__ATOMIC_RELEASE);
    if(tbPlaneAsleep()) {
        tbPlaneDrop();
    } else if(rc<0) {
        tbPlaneFault();
    } else if(rc==0) {
        p.active=false;
        for(unsigned e=0;e<BALDUR_DPU_MAX_EXTRA_LAYERS;++e) {
            p.pools[e].active=false;p.pools[e].shownSlot=~0u;p.pools[e].req={};
        }
    } else {
        tbPublishLatchedMulti(reqs,slots,doneReq);
    }
    if(doneReq) {
        transferred=true;stat(8);native_legacy_transfer_observed(kIOReturnSuccess,doneReq,0);
        finishTransfer(doneReq,false,mach_absolute_time());
        kickOnce();
    }
}
void tbPlaneCommit(const OriginalLegacySwapRequest *r) {
    auto &p=tbPlane();if(p.pending!=r || p.owner!=this)return;
    p.pending=nullptr;
    if(tbPlaneAsleep()){tbPlaneDrop();return;}
    if(p.multiLayer) {
        if(p.remove || !p.advertised){tbPlaneDrop(false,true);return;}
        const int rc=baldur_dpu_layers_try_present(p.nextReqs,BALDUR_DPU_MAX_EXTRA_LAYERS);
        if(rc<0){tbPlaneFault();return;}
        if(rc==0){tbPlaneDrop(false,true);return;}
        tbPublishLatchedMulti(p.nextReqs,p.nextSlots,r);
        for(unsigned e=0;e<BALDUR_DPU_MAX_EXTRA_LAYERS;++e)p.nextSlots[e]=~0u;
        return;
    }
    if(p.remove || (!p.testNext && !p.advertised)){tbPlaneDrop(false,true);return;}
    if(!baldur_dpu_overlay_present(&p.next)){tbPlaneFault();return;}
    p.slot^=1u;p.active=true;p.pulse=p.testNext;p.submits++;
    const bool cursorOnly=p.cursorCaps && tbPlaneOnlySecond(tbPlaneWord(r,kRequestMasks));
    if(p.pulse) {
        p.verified=false;
        if(p.timer->setTimeoutMS(p.flipsLeft?400:4000)!=kIOReturnSuccess){tbPlaneDrop();return;}
    } else {
        ++p.surfaces;if(cursorOnly)++p.cursorOnly;
    }
    if(p.pulse || p.surfaces<=2 || !(p.surfaces%120) || (cursorOnly && p.cursorOnly==1)) {
        tbPlaneReport(p.pulse?"test":(cursorOnly?"cursor-only":"surface"));
    }
}
bool tbPlaneKick(const OriginalLegacySwapRequest *r) {
    auto &p=tbPlane();
    const bool owner=p.owner==this;
    // The default DP-capable panel has no overlay owner. Only a live,
    // full-size primary may switch its wait strategy without that owner.
    const bool pace=primary && logicalPM && tbLandscape && !tbHalfSize &&
        (owner || !p.owner) && !tbPlaneAsleep();
    unsigned mode=0;
    if(p.pending!=r && (pace || (owner && p.enabled))) {
        mode=baldur_overlay_take_test();
        if(pace && (mode==4 || mode==5))baldur_pacing_set_irq(mode==5);
    }
    if(!owner)return false;
    const auto mask=tbPlaneWord(r,kRequestMasks);
    if(p.multiLayer) {
        if(p.asyncReq) {
            transferred=true;
            return true;
        }
        if(tbPlaneBgOnly(mask,tbPlaneWord(r,kRequestMasks+4),tbPlaneWord(r,kRequestMasks+8))) {
            transferred=true;stat(8);native_legacy_transfer_observed(kIOReturnSuccess,r,0);
            finishTransfer(r,false,mach_absolute_time());return true;
        }
        const bool asleep=tbPlaneAsleep();
        const bool layersEn=p.enabled && p.advertised && !asleep && baldur_dpu_layers_enable_get()!=0;
        if(!layersEn) {
            if(p.active && ((mask&1u) || (mask&0xeu))) { p.pending=r; p.remove=true; }
        } else if(p.pending!=r) {
            bool anyUpdatedSurf=false;
            for(unsigned i=1u;i<4u;++i) {
                if((mask&(1u<<i)) && tbPlaneSurfaceAt(r,i)){anyUpdatedSurf=true;break;}
            }
            const bool cursorOnlyReady=p.cursorFence && (mask&0xfu)==2u && anyUpdatedSurf &&
                tbCursorSourceReady(r,tbPlaneSurfaceAt(r,1u),this);
            if(anyUpdatedSurf && !cursorOnlyReady && !gpuWrote(r)){transferred=true;return true;}
            bool anyDesired=false,anyChanged=false,copyFail=false;
            for(unsigned i=1u;i<4u;++i) {
                const unsigned e=i-1u;
                p.nextReqs[e]={};p.nextSlots[e]=~0u;
                if(!(mask&(1u<<i))) {
                    if(p.pools[e].active){p.nextReqs[e]=p.pools[e].req;anyDesired=true;}
                } else {
                    OSObject *s=tbPlaneSurfaceAt(r,i);
                    if(s) {
                        if(!tbLayerCopySlot(r,s,i,p.nextReqs[e],p.nextSlots[e])){copyFail=true;break;}
                        if(p.nextReqs[e].iova){anyDesired=true;anyChanged=true;}
                        else if(p.pools[e].active)anyChanged=true;
                    } else if(p.pools[e].active) {
                        anyChanged=true;
                    }
                }
            }
            if(copyFail) {
                tbPlaneFault();
            } else if(anyChanged || (!anyDesired && p.active)) {
                p.pending=r;
                p.remove=!anyDesired;
            }
        }
        if(tbPlaneOnlyExtra(mask)) {
            if(p.asyncCursor && p.pending==r &&
               __atomic_load_n(&p.job.state,__ATOMIC_ACQUIRE)==TbPlane::kAsyncIdle) {
                p.asyncReq=r;
                p.job.epoch=baldur_dpu_panel_epoch();
                p.job.remove=p.remove || !p.advertised;
                p.job.rc=0;
                memcpy(p.job.reqs,p.nextReqs,sizeof(p.job.reqs));
                memcpy(p.job.slots,p.nextSlots,sizeof(p.job.slots));
                __atomic_store_n(&p.job.state,TbPlane::kAsyncQueued,__ATOMIC_RELEASE);
                p.asyncRun->interruptOccurred(nullptr,nullptr,0);
                transferred=true;
                return true;
            }
            transferred=true;stat(8);native_legacy_transfer_observed(kIOReturnSuccess,r,0);
            finishTransfer(r,false,mach_absolute_time());return true;
        }
        return false;
    }
    const bool second=mask&2u;
    if(!p.enabled && p.active && (mask&1U)){p.pending=r;p.remove=true;}
    if(p.enabled && p.pending!=r) {
        const bool asleep=tbPlaneAsleep();
        if(asleep && p.probe)tbPlaneDrop();
        if(mode==3){tbPublishLayers(false);tbPlaneDrop();tbPlaneReport("detach-off");}
        if((mode==2 || mode==6) && p.verified && !p.active && !p.advertised && !asleep) {
            if(mode==6 && p.timer && p.timer->setTimeoutMS(15000)==kIOReturnSuccess) {
                // Retain the cursor-only request guard until stop: an already
                // validated swap may outlive the advertised capability.
                p.probe=p.cursor=true;
                tbPublishLayers(true,true);
                if(!p.advertised)tbPlaneDrop();
                tbPlaneReport(p.advertised?"cursor-probe":"cursor-unavailable");
            } else if(mode==2) {
                tbPublishLayers(true);tbPlaneReport("detach-on");
            }
        }
        OSObject *s=second && p.advertised && !asleep?tbPlaneSurface(r):nullptr;
        const bool test=(mode==1 || mode==7) && p.timer && !p.active && !s && !asleep && (mask&1u) && !p.advertised;
        if(s || test) {
            if(s && !gpuWrote(r)){transferred=true;return true;}
            if(!tbPlaneCopy(r,s,test))tbPlaneFault();
            else {p.pending=r;p.testNext=test;p.flipsLeft=test && mode==7?9:0;}
        } else if(p.active && (((second || !p.advertised) && !p.pulse) || asleep)) {
            p.pending=r;p.remove=true;
        }
    }
    // Even a previously validated, now withdrawn cursor must retire exactly
    // once. Never pass its stale desktop ID to the full-frame/blank path.
    if(tbPlaneOnlySecond(mask)) {
        transferred=true;stat(8);native_legacy_transfer_observed(kIOReturnSuccess,r,0);
        finishTransfer(r,false,mach_absolute_time());return true;
    }
    return false;
}
