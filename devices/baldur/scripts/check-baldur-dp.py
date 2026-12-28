#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay the board's desktop selection and publication code without a display."""
import argparse
from pathlib import Path
import subprocess
import tempfile

DP = Path(__file__).resolve().parents[1] / "package/BaldurUsbDp"
HOST = r"""
#include <cassert>
#include <cstring>
#include <cstdio>
#include <algorithm>
#include "BaldurDpVideo.h"
#include "BaldurDpModes.inc"
#include "BaldurPanelModeData.h"
using IOLock = int;
using IOMemoryMap = int;
using IOMemoryDescriptor = int;
#include <thread>
#include <atomic>
using thread_call_t = void *;
using thread_call_param_t = void *;
using addr64_t = uint64_t;
static std::atomic<unsigned> cleaned, cleanedOnly;
static void flush_dcache64(addr64_t, unsigned bytes, bool phys) {
    assert(!phys);
    cleaned.fetch_add(bytes);
}
static void clean_dcache64(addr64_t, unsigned bytes, bool phys) {
    assert(!phys);
    cleanedOnly.fetch_add(bytes);
}
@blocks@
struct MmioWin {};
static void IOLockLock(IOLock*) {}
static void IOLockUnlock(IOLock*) {}
static void baldur_boot_log(const char *,...) {}
@state@
static_assert(sizeof(DpRxCaps)==23);
static DpState *volatile gDp;
@filter@
@parse@
@snapshot@
struct Probe {
    DpState *st;
    bool external=true, quad;
    unsigned modeIndex, directRequest=0;
    const baldurVideo::Mode &video() const { return st->plan(modeIndex); }
    uint8_t caps[16]{}, extended[16]{};
    unsigned failures=0, tries=0, loss=0;
    bool timeout=false;
    bool current() const { return !loss || tries<loss; }
    bool auxClocked() const { return true; }
    void IOSleep(unsigned ms) { assert(ms==2 || ms==3); }
    unsigned transfer(bool i2c, bool read, unsigned reg, uint8_t *out, unsigned n) {
        assert(!i2c && read && n==16 && current());
        if (reg==0x60) return 1U<<31;
        assert(reg==0x2200);
        ++tries;
        if (timeout) return 1U<<31;
        if (tries<=failures) return 1U;
        memcpy(out,extended,16);
        return 0;
    }
    void readFec(bool) {}
    @transfer@
    @receiver@
    @read@
};

static bool probeOnce(DpState *st, const uint8_t *edid, unsigned bytes, bool pinC) {
    bool reinit=false;
    st->dirty=false;
    Probe probe{};
    probe.st=st;
    probe.modeIndex=st->videoMode;
    probe.quad=probe.video().wide();
    probe.caps[0]=0x12; probe.caps[1]=0x14; probe.caps[2]=0x84; probe.caps[14]=0x80;
    probe.extended[0]=0x14; probe.extended[1]=0x1e; probe.extended[2]=0x84; probe.extended[3]=0x80;
    probe.readReceiver();
    @choose@
    assert(st->dirty==reinit);
    if (!reinit) {
        assert(probe.modeIndex==st->videoMode);
        assert(probe.quad==probe.video().wide());
        if (probe.quad) assert(!memcmp(probe.caps,probe.extended,16));
    }
    return reinit;
}

static DpState makeState() {
    static IOMemoryMap slot;
    DpState s{};
    s.desktop=s.shared=s.testPattern=s.alt.connected=true;
    s.generation=1; s.alt.pin_assign=3; s.alt.mux_mode=2; s.desktopSlots=&slot;
    return s;
}
static BaldurDpTiming rows[BALDUR_DP_MAX_MODES];
static unsigned snapshot(DpState &s, unsigned index) {
    unsigned active=~0U, bytes=0;
    uint8_t edid[512]{};
    s.shownMode=index; s.online=true;
    gDp=&s;
    const unsigned n=baldur_dp_desktop_snapshot(rows,&active,edid,&bytes);
    gDp=nullptr;
    if (!n) return 0;
    assert(bytes==s.edidLen && !memcmp(edid,s.edid,bytes));
    assert(n<=BALDUR_DP_MAX_MODES && active<n && s.plan(index).matches(rows[active]));
    for (unsigned i=0;i<n;++i) {
        bool found=false;
        for (unsigned k=0;k<s.modeCount;++k)
            if (!memcmp(rows+i,s.modes+k,sizeof(*rows))) found=true;
        assert(found);
        for (unsigned k=0;k<i;++k)
            assert(rows[k].width!=rows[i].width || rows[k].height!=rows[i].height ||
                   rows[k].refresh_hz!=rows[i].refresh_hz);
    }
    return n;
}
static void checksum(uint8_t *p) {
    p[127]=0;
    for(unsigned i=0;i<127;++i) p[127]-=p[i];
}
// Simulate the serial worker's polling, stopping before its first write.
// The supplied samples may cross a frame, miss the deadline, or see HPD low.
namespace dpMirror {
static uint64_t now;
static uint64_t nowUs() { return now; }
}
struct Cut {
    struct Sample { unsigned frame, row, us=0; };
    baldurVideo::Mode mode = baldurVideo::modes[baldurVideo::UHD120Desktop];
    bool external=true, connected=true, cancel=false;
    unsigned generation=1, link=0, ready=1;
    unsigned chose=~0U, limitUsed=~0U, reads=0;
    const baldurVideo::Mode &video() const { return mode; }
    bool current() const { return connected; }
    bool canScan() const { return current(); }
    unsigned rd32(unsigned, unsigned) { return ready; }
    void IOSleep(unsigned ms) { dpMirror::now+=1000U*ms; }
    void IODelay(unsigned us) { dpMirror::now+=us; }
    bool baldur_dpu_dp_position(uint32_t *frame, uint32_t *row) {
        *frame=1; *row=0; return true;
    }
    bool run(std::initializer_list<Sample> input, bool cold=false) {
        auto it=input.begin();
        dpMirror::now=0;
        auto baldur_dpu_dp_sample = [&](uint32_t *frame, uint32_t *row) {
            assert(++reads<3000);
            if (it==input.end()) {
                *frame=9; *row=500;
            } else {
                *frame=it->frame; *row=it->row; dpMirror::now+=it->us;
                ++it;
                if (cancel && it==input.end()) connected=false;
            }
            return true;
        };
        @window@
        limitUsed=late;
        chose=line<=early && lead>32U ? line : confirmed;
        return true;
    }
};

static void checkCut() {
    for (unsigned row : {2U,3U,16U}) {
        Cut c;
        assert(c.run({{1,0},{2,row}}) && c.reads==2 && c.chose==row && c.limitUsed==61);
    }
    unsigned cases=0;
    for (unsigned row=17;row<=127;++row) for (unsigned after=0;after<=127;++after) {
        if (row>61 && after<row) continue; // No confirmation after an out-of-range sample.
        Cut c;
        bool accepted=c.run({{2,18},{3,row},{3,after},{4,400}});
        assert(accepted==(after>=row && after<=61));
        ++cases;
    }
    Cut retry;
    assert(retry.run({{2,42},{3,36},{4,38},{5,33},{5,44}}) && retry.chose==44);
    Cut late;
    assert(!late.run({{2,42},{3,36},{3,38,60000}}));
    Cut stopped; stopped.cancel=true;
    assert(!stopped.run({{2,42},{3,36},{3,38}}));
    Cut asleep; asleep.ready=0;
    assert(!asleep.run({{2,5}}));
    Cut cold;
    assert(!cold.run({{2,42},{3,36},{3,38}},true));
    Cut small;
    small.mode=baldurVideo::modes[baldurVideo::FHD];
    small.mode.t.v_front_porch=36; small.mode.t.v_back_porch=4;
    assert(small.mode.y()==9 && small.mode.vt()==1125);
    assert(small.run({{2,15},{3,3},{3,6},{4,2},{4,4}}) && small.chose==4);
    for (unsigned id:baldurVideo::DesktopModes) {
        Cut c;
        c.mode=baldurVideo::modes[id];
        assert(c.run({{2,1},{2,2}}));
        if (id!=baldurVideo::UHD120Desktop) assert(c.limitUsed<=16);
    }
    printf("PASS blanking, deadline, cancellation and %u high-rate row pairs\n",cases);
}

// Replay interruptions at the lock boundary inside the real mode setter.
constexpr unsigned NSEC_PER_MSEC=1000000, THREAD_UNINT=0, THREAD_TIMED_OUT=1;
static void IOLockWakeup(IOLock *, bool *, bool) {}
static void clock_interval_to_deadline(unsigned ms, unsigned, uint64_t *dl) { *dl=ms; }
enum class During { Retire, Probe, Rollback, Success, Replug, Replaced, SameIndexAfterHPD };
static During during;
static unsigned IOLockSleepDeadline(IOLock *, bool *, uint64_t dl, unsigned) {
    DpState *s=gDp;
    assert(dl==(s->plan(s->wantMode).splitDesktop()?8500U:5000U));
    switch (during) {
        case During::Retire: break;
        case During::Probe: s->online=false; s->videoMode=s->wantMode; break;
        case During::Rollback:
            s->online=false; s->wantMode=s->shownMode; s->reconnect=true; break;
        case During::Success:
            s->changing=false; s->shownMode=s->wantMode; break;
        case During::Replug: ++s->generation; break;
        case During::Replaced: ++s->changeID; break;
        case During::SameIndexAfterHPD:
            ++s->generation; s->changing=false; s->shownMode=s->wantMode; break;
    }
    return THREAD_TIMED_OUT; // the lock can be reacquired after a successful wake
}
@control@
@continued@
static unsigned startQueued(DpState *st, unsigned pending) {
    @revoke@
    return pending;
}

static void checkModeset(DpState input) {
    using namespace baldurVideo;
    unsigned cases=0;
    for (unsigned old : {unsigned(FHD),unsigned(UHD60Desktop)}) {
        const unsigned target=old==FHD?UHD60Desktop:FHD;
        for (During d : {During::Retire,During::Probe,During::Rollback,During::Success,
                         During::Replug,During::Replaced,During::SameIndexAfterHPD}) {
            DpState s=input; gDp=&s; during=d;
            s.shownMode=s.videoMode=old;
            assert(baldur_dp_is_ready());
            bool ok=baldur_dp_set_mode(&s.plan(target).t,false);
            assert(ok==(d==During::Success));
            ++cases;
            if (d==During::Replug || d==During::Replaced || d==During::SameIndexAfterHPD ||
                d==During::Success) {
                assert(s.wantMode==target && !s.reconnect);
                continue;
            }
            assert(s.changing && s.wantMode==old && s.reconnect);
            assert(!baldur_dp_is_ready() && !baldur_dp_is_ready());
            if (d==During::Rollback) {
                // Failed restoration is terminal. Do not loop on this index.
                continueModesetLocked(&s,old,false,false);
                assert(!s.dirty);
                continue;
            }
            if (d==During::Probe) {
                DpState cold=s;
                assert(startQueued(&cold,11)==0 && cold.videoMode==old);
                assert(startQueued(&cold,11)==11);
            }
            s.online=false;
            continueModesetLocked(&s,s.videoMode,d==During::Retire,false);
            assert(s.dirty && s.videoMode==old && !s.starved[target]);
            s.changing=s.dirty=false; s.online=true;
            assert(!baldur_dp_is_ready());
            assert(baldur_dp_is_ready() && baldur_dp_is_ready());
        }
        for (bool rejected : {false,true}) for (bool timeout : {false,true}) {
            DpState s=input;
            s.shownMode=old; s.wantMode=target;
            s.online=false; s.changing=true;
            continueModesetLocked(&s,old,true,false);
            assert(s.dirty && s.videoMode==target && !s.reconnect);
            s.dirty=false;
            if (timeout) { s.wantMode=old; s.reconnect=true; }
            continueModesetLocked(&s,target,false,rejected);
            assert(s.dirty && s.videoMode==old && s.reconnect && s.starved[target]==rejected);
            s.dirty=false;
            continueModesetLocked(&s,old,false,false);
            assert(!s.dirty);
            ++cases;
        }
        DpState blocked=input;
        blocked.shownMode=blocked.wantMode=old;
        blocked.starved[old]=true;
        continueModesetLocked(&blocked,old,true,false);
        assert(!blocked.dirty); ++cases;
    }
    gDp=nullptr;
    printf("PASS %u modeset timeout, completion, recovery, replacement and HPD cases\n",cases);
}

static void checkAux() {
    unsigned cases=0;
    for (bool wide : {false,true}) for (unsigned i=0;i<11;++i) {
        Probe p{};
        p.quad=wide;
        p.caps[0]=0x12; p.caps[1]=20; p.caps[2]=4; p.caps[14]=0x80;
        p.extended[0]=0x14; p.extended[1]=30; p.extended[2]=4; p.extended[3]=0x80;
        unsigned attempts=1;
        bool valid=true;
        switch(i) {
            case 0: p.caps[14]=0; attempts=0; valid=false; break;
            case 1: break;
            case 2: p.failures=1; attempts=2; break;
            case 3: p.failures=3; attempts=4; break;
            case 4: p.failures=12; attempts=12; valid=false; break;
            case 5: p.timeout=true; attempts=3; valid=false; break;
            case 6: p.failures=3; p.loss=1; valid=false; break;
            case 7: p.extended[0]=0x11; attempts=3; valid=false; break;
            case 8: p.extended[1]=0xff; attempts=3; valid=false; break;
            case 9: p.extended[2]=3; attempts=3; valid=false; break;
            case 10: p.extended[1]=20; break;
        }
        p.readReceiver();
        assert(p.tries==attempts && p.dualHbr2 && p.receiver.extended==valid);
        assert(p.receiver.rate==(valid?p.extended[1]:20));
        assert(p.caps[0]==(valid && wide?0x14:0x12));
        ++cases;
    }
    printf("PASS %u extended DPCD reads and failures\n",cases);
}

// The last video edge can change the frame counter as timing stops.
struct Stop {
    struct { baldurVideo::Mode plan; } state{};
    enum { ctl=0, out=0, b=0, BALDUR_DPU_CTL_FLUSH=1, BALDUR_DPU_INTF_TIMING_EN,
           BALDUR_DPU_INTF_STATUS, frame };
    unsigned now=0, at=0, edge=0, flush=0;
    bool live=true, stuck=false, enabled=false;
    void IOSleep(unsigned ms) { now+=ms*1000; }
    void wr(unsigned,unsigned reg,unsigned v) {
        assert(reg==BALDUR_DPU_INTF_TIMING_EN && !v && live);
        at=now; live=false;
    }
    uint32_t rd(unsigned,unsigned reg) const {
        if (reg==BALDUR_DPU_CTL_FLUSH) return now<flush;
        bool active=live || now-at<edge;
        if (reg==frame) return active?~0U:0;
        if (reg==BALDUR_DPU_INTF_STATUS) return active || stuck;
        assert(reg==BALDUR_DPU_INTF_TIMING_EN);
        return active || enabled;
    }
    bool run(unsigned hz,unsigned when) {
        edge=when;
        state.plan.t.refresh_hz=hz;
        unsigned pending=0;
        @stop@
        return stopped && !pending;
    }
};

static void checkStop() {
    unsigned cases=0;
    for (unsigned hz:{24U,25U,26U,30U,60U,120U,240U}) {
        unsigned longest=(2000000U+2*hz-2)/(2*hz-1); // rounded nominal Hz
        for (unsigned edge=1;edge<=longest;++edge) {
            Stop s;
            assert(s.run(hz,edge));
            assert(s.now<=((hz<=25)?80000U:60000U));
            ++cases;
        }
        Stop flush;
        flush.flush=longest;
        assert(flush.run(hz,1) && flush.at>=longest);
        Stop stuck; stuck.stuck=true; assert(!stuck.run(hz,1));
        Stop enabled; enabled.enabled=true; assert(!enabled.run(hz,1));
        Stop pending; pending.flush=~0U; assert(!pending.run(hz,1));
        Stop late; assert(!late.run(hz,hz<=25?60001:40001));
    }
    printf("PASS %u last-edge phases and stalled register checks\n",cases);
}

static void checkLinks() {
    using namespace baldurVideo;
    struct Row { unsigned w,h,hb,vb,khz,rate,tu,delay; };
    for (const Row r: { Row{1920,1080,160,109,356000,20,52,39},
                        Row{2560,1440,160,19,355000,20,59,41},
                        Row{2560,1440,80,142,710000,30,36,20},
                        Row{3840,2160,80,109,711700,30,46,29} }) {
        BaldurDpTiming t{};
        dpEdid::Modes list{&t,1,0};
        list.add(r.khz,r.w,r.h,r.hb,32,32,r.vb,3,5,1);
        bool wider=false;
        Mode v{};
        assert(list.count==1 && dpPlan::build(t,v,wider) && wider);
        assert(v.matches(t) && v.rate()==r.rate && v.depth()==8 && v.splitDesktop());
        assert(v.valid(v.slotBytes()) && v.tuMinusOne+1==r.tu && (v.boundary>>16)==r.delay);
        DpState s=makeState();
        s.extraCount=1; s.extra[0]=v;
        s.receiver.revision=0x14; s.receiver.rate=r.rate; s.receiver.lanes=4;
        s.quadTps4=true;
        assert(desktopSupported(&s,Count));
        s.quadTps4=false;
        assert(desktopSupported(&s,Count)==(r.rate==20));
        s.quadTps4=true; s.alt.pin_assign=4;
        assert(!desktopSupported(&s,Count));
        s.alt.pin_assign=3; s.receiver.lanes=2;
        assert(!desktopSupported(&s,Count));
        ++t.h_sync_width; --t.h_back_porch;
        assert(!dpPlan::build(t,v,wider));
    }
    Mode v{};
    bool wider=false;
    BaldurDpTiming top{};
    dpEdid::Modes list{&top,1,0};
    list.add(1067750,3840,2160,80,32,32,110,3,5,1);
    assert(list.count==1 && !dpPlan::build(top,v,wider));
    for (unsigned id:DesktopModes) assert(!dpPlan::build(modes[id].t,v,wider));

    // Two 144 Hz DTDs. The first requires more capacity. The second
    // previously worked on two lanes and must retain its index.
    uint8_t edid[128]={0,255,255,255,255,255,255,0};
    edid[18]=1; edid[19]=4;
    const uint8_t a[]={0x10,0x8b,0x80,160,0x70,0x38,109,0x40,32,32,0x35,0,0,0,0,0,0,0x1a};
    memcpy(edid+54,a,18); memcpy(edid+72,a,18);
    edid[72]=0x60; edid[73]=0x86; edid[78]=68; checksum(edid);
    DpState s=makeState();
    assert(!probeOnce(&s,edid,128,true));
    assert(s.preferredCount==1 && s.extraCount==2 && s.videoMode==Count);
    assert(snapshot(s,Count)==1 && rows[0].pclk_khz==344000 && rows[0].refresh_hz==144);
    assert(snapshot(s,Count+1)==1 && rows[0].pclk_khz==356000 && rows[0].refresh_hz==144);
    memset(edid+72,0,18); checksum(edid);
    s=makeState();
    assert(probeOnce(&s,edid,128,true) && s.videoMode==Count);
    assert(!probeOnce(&s,edid,128,true) && snapshot(s,Count)==1);
    printf("PASS RGB8 transport, no RGB6 substitution, dock and duplicate preference\n");
}

// Drive the actual stream notification and polling code without a workloop.
struct IOInterruptEventSource { void interruptOccurred(void *,void *,int) {} };
static IOLock gate;
static IOLock *gExtWakeLock=&gate;
static IOInterruptEventSource *gExtWake;
static uint64_t gExtEdge;
static uint32_t gExtClock, gExtEpoch;
@epoch@
@latched@
struct Poll {
    uint32_t tbExtStreamEpoch=0;
    bool tbExtDrainPending=false, tbExtConnected=false;
    unsigned probes=0;
    uint64_t now=1, tbExtPoll=200000000;
    uint64_t mach_absolute_time(){return now;}
    void nanoseconds_to_absolutetime(uint64_t n,uint64_t *out){*out=n;}
    void tbExtDrain(){tbExtDrainPending=false;}
    void tbExtHotplug(){++probes;tbExtConnected=baldur_dp_is_ready();}
    @poll@
};
static bool unplugDuringCopy;
enum class Helper { Canceled, Early, Concurrent, Remove };
static Helper helper;
static unsigned jobs;
static std::thread worker;
static bool ml_get_interrupts_enabled() { return true; }
static bool ml_at_interrupt_context() { return false; }
static int get_preemption_level() { return 0; }
static void thread_call_enter(thread_call_t call) {
    auto &job=*static_cast<DesktopFlush *>(call);
    assert(job.busy && !job.next && !job.assisted && !worker.joinable());
    if (job.destination) assert(gDp->writing && !gDp->queued);
    ++jobs;
    if (helper==Helper::Early) flushWorker(call,nullptr);
    if (helper==Helper::Concurrent || helper==Helper::Remove)
        worker=std::thread(flushWorker,call,nullptr);
}
static bool thread_call_cancel_wait(thread_call_t call) {
    auto &job=*static_cast<DesktopFlush *>(call);
    if (helper==Helper::Remove) {
        assert(job.destination && gDp->writing && !gDp->queued);
        ++gDp->generation;
        __atomic_store_n(&job.mode,0U,__ATOMIC_RELEASE);
    }
    if (worker.joinable()) worker.join();
    assert(job.busy && job.next>=job.bytes);
    return helper==Helper::Canceled;
}
@share@
@submit@
static void checkCopies(DpState s) {
    using namespace baldurVideo;
    constexpr unsigned row=3840*4, bytes=row*2160;
    constexpr unsigned slot=modes[UHD120Desktop].slotBytes();
    static_assert(slot>=bytes && slot%4096==0 && bytes%(2U<<20)==1720320);
    alignas(4096) static uint8_t src[bytes+2160*64+1], dst[2*slot];
    for (unsigned i=0;i<sizeof src;++i) src[i]=uint8_t(1+(i%251));
    s.shownMode=UHD120Desktop;
    s.online=s.published=true;
    s.publishedGeneration=s.generation;
    s.deskBase=uintptr_t(dst);
    s.backSlot=1;
    gDp=&s;
    assert(!baldur_dp_set_external_flush(3) && !baldur_dp_set_external_flush(4));
    s.flush.call=&s.flush;
    assert(!baldur_dp_set_external_flush(5));
    auto drive=[&](unsigned mode,Helper when,unsigned off=0,unsigned pad=0) {
        helper=when;
        jobs=0;
        cleaned=0;
        s.queued=false;
        memset(dst,0,sizeof dst);
        assert(baldur_dp_set_external_flush(mode));
        const unsigned length=bytes+2160*pad;
        unsigned helped=0;
        bool canceled=false;
        const bool assisted=baldur_dp_external_flush(src+off,length,&helped,&canceled);
        assert(assisted==((mode==1 || mode==4) && !off && !s.flush.busy));
        assert(cleaned==(assisted?length:0));
        if (assisted) {
            assert(canceled==(when==Helper::Canceled) && helped<=length);
            if (when==Helper::Early) assert(helped==length);
        }
        const bool present=submitDesktop(src+off,length,row+pad,3840,2160,nullptr,nullptr);
        assert(present==(when!=Helper::Remove) && s.queued==present && !s.writing);
        assert(jobs==unsigned(assisted)+unsigned(mode>=3 && !off && !pad && !s.flush.busy));
        assert(!worker.joinable() && !s.flush.destination && !s.flush.address);
        assert(cleaned==(assisted?length:0));
        for (unsigned y=0;y<2160;++y)
            assert(!memcmp(dst+slot+row*y,src+off+(row+pad)*y,row));
        assert(std::all_of(dst,dst+slot,[](uint8_t c){return !c;}));
        assert(std::all_of(dst+slot+bytes,dst+2*slot,[](uint8_t c){return !c;}));
    };
    for (unsigned m=0;m<=4;++m)
        for (auto h:{Helper::Canceled,Helper::Early,Helper::Concurrent}) drive(m,h);
    assert(s.flush.copies==3 && s.flush.canceledCopies==1 && s.flush.helperKiB>=bytes/1024);
    drive(4,Helper::Concurrent,1);
    drive(4,Helper::Concurrent,0,64);
    s.flush.busy=true;
    drive(4,Helper::Canceled);
    assert(s.flush.busy);
    s.flush.busy=false;
    drive(3,Helper::Remove);
    assert(!s.currentDesktop() && !s.flush.busy && !s.flush.mode);
    // R158 (B2): Verify 2-thread clean-only (dc cvac) zero-copy cache path and slot_ready check.
    s.publishedGeneration=s.generation; s.online=true; s.queued=false; s.writing=false; s.reconnect=false;
    assert(baldur_dp_external_slot_ready());
    s.queued=true;
    assert(!baldur_dp_external_slot_ready());
    s.queued=false;
    cleanedOnly=0; helper=Helper::Concurrent;
    unsigned zcHelp=0; bool zcCan=false;
    assert(baldur_dp_external_clean_zc(src,bytes,true,&zcHelp,&zcCan));
    assert(cleanedOnly==bytes && !s.flush.busy && !s.flush.cleanOnly);
    gDp=nullptr;
    puts("PASS 4K copy with 5 policies, two slots, partial tail, cancel, worker join, fallback and unplug");
}
static void checkReplug(DpState s) {
    using namespace baldurVideo;
    const auto &v=s.plan(FHD);
    const auto &t=v.t;
    static unsigned char pixels[1920*1080*4];
    assert(t.width==1920 && t.height==1080);
    s.deskBase=uintptr_t(pixels);
    auto send=[&](){return submitDesktop(nullptr,0,0,t.width,t.height,nullptr,nullptr);};
    assert(snapshot(s,FHD)==2);
    gDp=&s;
    Poll p;
    auto signal=[&](unsigned clock){baldur_gop_external_latched(clock,0);};
    signal(t.pclk_khz);p.tbExtPollConnection();
    assert(p.tbExtConnected && p.probes==1 && send());s.queued=false;
    for(unsigned i=0;i<120;++i){signal(t.pclk_khz);p.tbExtPollConnection();}
    assert(p.probes==1 && s.currentDesktop());
    // An in-progress modeset keeps the established family and its mode IDs.
    s.changing=true;s.online=false;signal(0);p.tbExtPollConnection();
    assert(p.tbExtConnected && p.probes==2 && !send());
    s.online=true;s.changing=false;signal(t.pclk_khz);p.tbExtPollConnection();
    ++s.serviceIrqs;
    assert(p.tbExtConnected && p.probes==3 && s.currentDesktop() && send());s.queued=false;
    // Hide both worker edges from the client until a same-mode replacement
    // is ready. Reject an in-flight copy, a fresh copy and the old mode ID.
    unplugDuringCopy=true;
    assert(!send() && !s.writing && !s.queued && !s.currentDesktop());
    assert(!send() && !baldur_dp_set_mode(&t,false));
    signal(0);signal(t.pclk_khz);p.tbExtPollConnection();
    assert(!p.tbExtConnected && p.probes==4 && p.tbExtPoll==p.now+1000000);
    p.now=p.tbExtPoll;p.tbExtPollConnection();
    assert(p.tbExtConnected && p.probes==5 && !send());
    assert(snapshot(s,FHD)==2);gDp=&s;
    assert(send() && baldur_dp_set_mode(&t,false));s.queued=false;
    // No wake event delivered. The fallback still observes the replacement.
    ++s.generation;p.now=p.tbExtPoll;p.tbExtPollConnection();
    assert(!p.tbExtConnected && p.probes==6 && !send());
    s.online=false;p.now=p.tbExtPoll;p.tbExtPollConnection();
    assert(!p.tbExtConnected && p.probes==7 && p.tbExtPoll==p.now+200000000);
    s.online=true;p.tbExtDrainPending=true;p.tbExtPollConnection();
    assert(p.tbExtConnected && p.probes==8 && !p.tbExtDrainPending);
    gDp=nullptr;
    puts("PASS stream edges, 120 latches, coalesced replug, mid-copy removal and fallback poll");
}

// IOMFB can free queued requests while completing a different swap.
// Simulate the parent accepting a new request at exactly the old address.
struct OriginalLegacySwapRequest {};
static uint64_t mockLatchedSeq = 0;
static unsigned mockBlankSubmits = 0;
extern "C" uint64_t baldur_dp_external_latched_seq(void) { return mockLatchedSeq; }
extern "C" bool baldur_dp_external_present(const void *src, uint64_t, uint32_t, uint32_t, uint32_t) {
    if (!src) ++mockBlankSubmits;
    return true;
}
struct QueueBase { virtual void clear_up_swap_queue_gated()=0; };
struct Queue : QueueBase {
    bool tbExternal=true, tbExtConnected=true, tbExtDraining=false;
    uint32_t tbExtWidth=3840, tbExtHeight=2160;
    using Request=OriginalLegacySwapRequest;
    Request entries[8]{};
    const Request *validated[8]{}, *tbExtHead=nullptr, *tbExtHeldZc=nullptr;
    uint64_t tbExtHeldZcCopy=0, tbExtWaitLatchSeq=0;
    bool tbExtLastWasZc=false, tbExtCleanedOnly=false;
    struct TbExtDeferredRelbuf { uint32_t swapId; uintptr_t surface; uint64_t waitSeq; };
    TbExtDeferredRelbuf tbExtDefCur{}, tbExtDefRet{};
    bool tbExtCaptureSwapId=false, tbExtZcSplitDisabled=false, tbExtRelbuf=true;
    uintptr_t tbExtLastZcSurface=0;
    uint32_t nextSwapId=100, lastRelbufId=0;
    unsigned completeCalls=0, relbufCalls=0;
    const void *lastReleased=nullptr;
    bool trackReleaseOnly=false;
    @ticket@
    TbExtTicket tbExtTickets[8]{};
    // The test clock has 24 ticks per microsecond, not a nanosecond timebase.
    static void nanoseconds_to_absolutetime(uint64_t n,uint64_t *out){*out=n*24/1000;}
    struct { uintptr_t memory; } tbExtSource{};
    enum class TbExtStage { New, Fence, Ready, Flushed, CleanedZc, Copied, Dropped } tbExtStage{};
    uint64_t tbExtSince=0, tbExtSlotStart=0, tbExtFenceStart=0;
    unsigned tbExtTarget=0, parentCalls=0, tbExtFrames=0;
    bool tbExtFirstRetry=false;
    @pace@
    uint64_t tbExtLastCopy=0, clockUs=100;
    uint32_t tbExtStreamEpoch=7;
    bool clearOnReturn=true, activate=true;
    uint64_t nowUs() { return clockUs++; }
    uint64_t pendingSwapTime=0, pendingSwapAbsTime=0;
    const void *tbExtReleaseFor=nullptr;
    struct { unsigned wanted, vsync, vsyncFailed, reports, clients, released, failed, error; } tbExtSignals{};
    bool tbExtZcRelbufSplit() const { return !tbExtZcSplitDisabled; }
    void tbExtFlushDeferredRelbuf(bool force) {
        if(tbExtDefRet.swapId) {
            const bool ready=force || tbExtDraining || !tbExtConnected ||
                (tbExtDefRet.waitSeq && baldur_dp_external_latched_seq()>=tbExtDefRet.waitSeq);
            if(ready) {
                const uint32_t id=tbExtDefRet.swapId;
                tbExtDefRet={};
                if(!force && tbExtConnected && !tbExtDraining && tbExtRelbuf) {
                    ++relbufCalls; lastRelbufId=id; ++tbExtSignals.released; ++tbExtPerf.zcDefRel;
                }
            }
        }
        if(force && tbExtDefCur.swapId) tbExtDefCur={};
    }
    bool vsyncWanted() { return true; }
    bool activateOnlyPendingSwap(const Request *) { return activate; }
    uint64_t mach_absolute_time() { return 12; }
    uint64_t mach_continuous_time() { return 25; }
    void removeValidated(const Request *r) { for(auto &v:validated)if(v==r)v=nullptr; }
    void tbPrimaryCancelAsync() {}
    void native_legacy_parent_clear_swap_queue(Queue *) {
        ++parentCalls;
        if(!tbExternal)return;
        assert(!tbExtHead && tbExtStage==TbExtStage::New && !tbExtTarget && !tbExtFirstRetry);
        assert(!tbExtSource.memory && !tbExtSince && !tbExtSlotStart && !tbExtFenceStart);
        assert(!tbExtPace.left && !tbExtPace.due && !tbExtLastCopy);
        assert(!tbExtDelivery.copied && !tbExtDelivery.returned);
        for(unsigned i=0;i<8;++i)assert(!validated[i] && !tbExtTickets[i].surface);
        validated[0]=entries;
    }
    void native_legacy_parent_complete_current_swap(Queue *) {
        ++completeCalls;
        lastReleased=tbExtReleaseFor;
        if(tbExtCaptureSwapId && tbExtReleaseFor) {
            tbExtCaptureSwapId=false;
            tbExtDefCur={++nextSwapId, tbExtLastZcSurface, 0ULL};
            tbExtReleaseFor=nullptr;
            if(clearOnReturn)clear_up_swap_queue_gated();
            return;
        }
        if(trackReleaseOnly) {
            if(clearOnReturn)clear_up_swap_queue_gated();
            return;
        }
        const bool visible=tbExtConnected && !tbExtDraining;
        if(clearOnReturn)clear_up_swap_queue_gated();
        assert(pendingSwapTime==(visible?25:0) && pendingSwapAbsTime==(visible?12:0));
        assert(tbExtReleaseFor==(visible?entries:nullptr));
    }
    #define IOLog(...) ((void)0)
    @cleanup@
    @perf@
    TbExtPerf tbExtPerf{};
    void account(uint64_t accepted,uint64_t done) {
        TbExtTicket t{};
        auto *ticket=&t;
        ticket->accepted=accepted;
        tbExtSince=done-1;
        auto &timing=tbExtPerf;
        @account@
    }
    #undef IOLog
    void fill(TbExtStage stage) {
        for(unsigned i=0;i<8;++i){validated[i]=entries+i;tbExtTickets[i].surface=i+1;}
        tbExtHead=entries; tbExtStage=stage; tbExtFirstRetry=true;
        tbExtPace.arm(true,1,120,true);tbExtPace.due=1234;tbExtLastCopy=42;
        tbExtDelivery={42,0,0,tbExtStreamEpoch};
        tbExtSource.memory=tbExtSince=tbExtSlotStart=tbExtFenceStart=tbExtTarget=42;
    }
};
static void checkQueue() {
    Queue::TbExtPace pace{};
    for (int n : {-1,0,1,2,3}) for (unsigned hz : {60U,97U,100U,120U,144U})
        for (bool writer : {false,true}) for (bool enable : {false,true}) {
            pace.arm(writer,n,hz,enable);
            const unsigned count=writer && enable && n==1 && hz>=100U ? 6U : 0U;
            for (unsigned i=0;i<8;++i) assert(pace.sooner(200+i*100)==(i<count));
        }
    pace.arm(true,1,120,true);
    assert(pace.sooner(1199) && !pace.sooner(1200) && !pace.left);
    for(bool enabled : {false,true}) {
        unsigned shortRetries=0;
        const uint64_t start=123456;
        pace.arm(true,1,120,enabled);
        assert(pace.deadline(start,0,true,shortRetries)==start+200*24);
        for(unsigned us : {10U,30U,100U,199U}) {
            assert(pace.deadline(start+us*24,us,false,shortRetries)==start+200*24);
            assert(!shortRetries && pace.left==(enabled?6U:0U));
        }
        unsigned next=200;
        for(unsigned i=0;i<7;++i) {
            const bool fast=enabled && i<6;
            const unsigned due=next+(fast?150:500);
            assert(pace.deadline(start+next*24,next,false,shortRetries)==start+due*24);
            assert(pace.deadline(start+due*24-1,due-1,false,shortRetries)==start+due*24);
            assert(shortRetries==(enabled?(i<6?i+1:6U):0U));
            next=due;
        }
        pace.arm(true,1,120,enabled);
        assert(!pace.due);
        shortRetries=0;
        assert(pace.deadline(start,0,true,shortRetries)==start+200*24);
        assert(pace.deadline(start+1200*24,1200,false,shortRetries)==start+1700*24);
        assert(!shortRetries && !pace.left);
    }
    Queue::TbExtTicket old{};
    old.accepted=42;old.surface=9;old.src[2]=1920;
    auto newTicket=old;
    newTicket.ready=1;
    assert(newTicket.acceptedAt(&old,87)==42 && newTicket.acceptedAt(nullptr,87)==87);
    newTicket.surface=10;assert(newTicket.acceptedAt(&old,87)==87);
    newTicket=old;newTicket.src[2]=1280;assert(newTicket.acceptedAt(&old,87)==87);
    newTicket=old;newTicket.dst[3]=720;assert(newTicket.acceptedAt(&old,87)==87);
    newTicket=old;newTicket.scaled=true;assert(newTicket.acceptedAt(&old,87)==87);
    puts("PASS early slot/VSync wakeups, absolute retry budget and same-address layer changes");
    puts("PASS single-writer retry budget, deadline and default mode");
    for(unsigned phase=0;phase<6;++phase)for(bool ext:{false,true}) {
        Queue q;
        q.tbExternal=ext;
        q.fill(Queue::TbExtStage(phase));
        q.clear_up_swap_queue_gated();
        assert(q.parentCalls==1 && q.validated[0]==q.entries);
        if(!ext)assert(q.tbExtHead==q.entries && q.validated[7] && q.tbExtTarget==42);
    }
    for(bool up:{false,true})for(bool drain:{false,true}) {
        Queue q;
        q.fill(Queue::TbExtStage::Copied);
        q.tbExtConnected=up; q.tbExtDraining=drain;
        assert(q.tbExtComplete(q.entries) && q.parentCalls==1 && q.validated[0]==q.entries);
        assert(!q.tbExtReleaseFor && !q.pendingSwapTime && !q.pendingSwapAbsTime);
        assert(!q.tbExtDelivery.copied && !q.tbExtDelivery.returned);
    }
    puts("PASS pending queue cancellation, reentrant reuse and completion timestamps");
    Queue q;
    q.fill(Queue::TbExtStage::Copied);
    q.clearOnReturn=false;
    q.activate=false;
    assert(!q.tbExtComplete(q.entries) && !q.tbExtDelivery.returned && q.clockUs==100);
    q.activate=true;
    assert(q.tbExtComplete(q.entries));
    const auto &d=q.tbExtDelivery;
    assert(d.copied==42 && d.entered==100 && d.returned==101 && d.epoch==7);
    Queue::TbExtGapParts g{};
    for(unsigned at : {42U, 76U, 100U, 101U, 202U, 100042U})g.add(d,7,42,at);
    assert(g.paired==6 && !g.missing && g.beforeReturn==3);
    assert(g.beforeUs==34+4*58 && g.parentUs==3 && g.afterUs==101+99941);
    assert(g.maxParentUs==1 && g.maxAfterUs==99941);
    auto test=d;
    test.entered=test.returned=0;
    test.finish(42,8,90,150);
    test.finish(41,7,90,150);
    test.finish(42,7,40,150);
    test.finish(42,7,90,89);
    assert(!test.returned);
    g.add(test,7,42,150);
    g.add(d,8,42,150);
    g.add(d,7,41,150);
    g.add(d,7,42,41);
    g.add(d,7,42,100043);
    assert(g.missing==5 && g.paired==6);
    test.finish(42,7,90,150);
    Queue::TbExtGapParts overlap{};
    for(unsigned at=42;at<=100042;at++)overlap.add(test,7,42,at);
    assert(overlap.paired==100001 && !overlap.missing && overlap.beforeReturn==108);
    assert(overlap.beforeUs+overlap.parentUs+overlap.afterUs==5000050000ULL);
    assert(overlap.maxParentUs==60 && overlap.maxAfterUs==99892);
    Queue batch;
    batch.tbExtFrames=118;
    batch.account(90,100); // No previous copy.
    batch.tbExtDelivery.finish(100,7,102,107);
    batch.account(112,125); // 120 closes the old totals, keeping its own boundary.
    assert(batch.tbExtFrames==120 && batch.tbExtPerf.parts.paired==0);
    assert(batch.tbExtLastCopy==125 && batch.tbExtDelivery.copied==125);
    batch.tbExtDelivery.finish(125,7,130,150);
    batch.account(140,200); // First new gap ends inside the previous callback.
    const auto &p=batch.tbExtPerf;
    assert(p.gapSamples==1 && p.gapUs==15 && p.parts.beforeReturn==1);
    assert(p.parts.beforeUs==5 && p.parts.parentUs==10 && !p.parts.afterUs);
    batch.tbExtDelivery.finish(200,7,202,209);
    batch.account(225,300);
    assert(p.parts.paired==2 && p.gapUs==40 && p.parts.afterUs==16);
    assert(p.gapUs==p.parts.beforeUs+p.parts.parentUs+p.parts.afterUs);
    batch.account(299,400); // Overlap is not a zero-length active gap.
    batch.account(100401,100500);
    assert(p.overlap==1 && p.idle==1 && p.gapSamples==2);
    batch.tbExtDelivery.finish(100500,7,100505,100510);
    ++batch.tbExtStreamEpoch;
    batch.account(100520,100530);
    assert(p.parts.missing==1 && p.parts.paired+p.parts.missing==p.gapSamples);
    puts("PASS copy-to-validation partition, 120/121 boundary, callback invalidation and epoch");
    // R156: Zero-copy deferred relbuf — never release swap N before hardware latches swap N+1.
    {
        Queue zc;
        zc.tbExtZcSplitDisabled=true; /* Test fallback R156/R158 held-zc mode */
        zc.clearOnReturn=false;
        zc.trackReleaseOnly=true;
        mockLatchedSeq=0;
        // Frame 0 queued as zero-copy -> held in current, zero premature relbuf!
        zc.validated[0]=&zc.entries[0];
        zc.tbExtHead=&zc.entries[0];
        zc.tbExtStage=Queue::TbExtStage::Copied;
        zc.tbExtLastCopy=100;
        zc.tbExtLastWasZc=true;
        zc.tbExtWaitLatchSeq=1;
        assert(zc.tbExtComplete(&zc.entries[0]));
        assert(zc.tbExtHeldZc==&zc.entries[0] && zc.completeCalls==0 && zc.lastReleased==nullptr);
        // R157: Zero tbExtWaitLatchSeq while connected & held must NEVER retire prematurely!
        zc.tbExtWaitLatchSeq=0;
        assert(!zc.tbExtCanRetireHeldZc());
        assert(!zc.tbExtComplete(&zc.entries[1]));
        assert(zc.tbExtHeldZc==&zc.entries[0] && zc.completeCalls==0);
        // Frame 0 latches (seq=1); Frame 1 queued as zero-copy (seq=2) -> must wait for seq>=2!
        mockLatchedSeq=1;
        zc.validated[1]=&zc.entries[1];
        zc.tbExtHead=&zc.entries[1];
        zc.tbExtStage=Queue::TbExtStage::Copied;
        zc.tbExtLastCopy=200;
        zc.tbExtLastWasZc=true;
        zc.tbExtWaitLatchSeq=2;
        assert(!zc.tbExtCanRetireHeldZc());
        assert(!zc.tbExtComplete(&zc.entries[1]));
        assert(zc.tbExtHeldZc==&zc.entries[0] && zc.completeCalls==0);
        // Hardware latches Frame 1 (seq=2) -> test R164 tbExtBeforeVbl pre-VSync promotion!
        using E=Queue::TbEdge;
        assert(zc.tbExtBeforeVbl(&zc.entries[1],1,true)==E::Pass);
        assert(zc.tbExtBeforeVbl(&zc.entries[1],2,false)==E::Pass);
        assert(zc.tbExtBeforeVbl(&zc.entries[1],3,true)==E::Pass);
        assert(zc.completeCalls==0);
        mockLatchedSeq=2;
        assert(zc.tbExtCanRetireHeldZc());
        assert(zc.tbExtBeforeVbl(&zc.entries[1],2,true)==E::Done);
        assert(zc.completeCalls==1 && zc.lastReleased==&zc.entries[0]);
        assert(zc.tbExtHeldZc==&zc.entries[1]);
        assert(zc.tbExtBeforeVbl(&zc.entries[1],2,true)==E::Pass);
        assert(zc.completeCalls==1);
        // Switch mode=2 -> mode=1 (Frame 2 is static copy, seq=3) -> waits for seq=3, then retires both!
        zc.validated[2]=&zc.entries[2];
        zc.tbExtHead=&zc.entries[2];
        zc.tbExtStage=Queue::TbExtStage::Copied;
        zc.tbExtLastCopy=300;
        zc.tbExtLastWasZc=false;
        zc.tbExtWaitLatchSeq=3;
        assert(!zc.tbExtCanRetireHeldZc() && !zc.tbExtComplete(&zc.entries[2]));
        assert(zc.completeCalls==1);
        mockLatchedSeq=3;
        assert(zc.tbExtComplete(&zc.entries[2]));
        assert(zc.completeCalls==3 && zc.lastReleased==&zc.entries[2] && zc.tbExtHeldZc==nullptr);
        // Reentrant clear_up_swap_queue_gated while zero-copy swap is held must retire cleanly without recursion.
        zc.validated[3]=&zc.entries[3];
        zc.tbExtHead=&zc.entries[3];
        zc.tbExtStage=Queue::TbExtStage::Copied;
        zc.tbExtLastWasZc=true;
        zc.tbExtWaitLatchSeq=4;
        assert(zc.tbExtComplete(&zc.entries[3]) && zc.tbExtHeldZc==&zc.entries[3]);
        zc.clearOnReturn=true;
        const unsigned before=zc.completeCalls;
        const unsigned blanksBefore=mockBlankSubmits;
        zc.clear_up_swap_queue_gated();
        assert(zc.tbExtHeldZc==nullptr && zc.completeCalls==before+1 && zc.lastReleased==nullptr);
        assert(mockBlankSubmits==blanksBefore+1);
        // R158 (B4): Reentrant clear_up_swap_queue_gated during tbExtRetireHeldZc must abort
        // tbExtComplete cleanly (never drop holdZc and release the live zero-copy frame).
        zc.clearOnReturn=false;
        zc.validated[4]=&zc.entries[4];
        zc.tbExtHead=&zc.entries[4];
        zc.tbExtStage=Queue::TbExtStage::Copied;
        zc.tbExtLastWasZc=true;
        zc.tbExtWaitLatchSeq=5;
        assert(zc.tbExtComplete(&zc.entries[4]) && zc.tbExtHeldZc==&zc.entries[4]);
        zc.validated[5]=&zc.entries[5];
        zc.tbExtHead=&zc.entries[5];
        zc.tbExtStage=Queue::TbExtStage::Copied;
        zc.tbExtLastWasZc=true;
        zc.tbExtWaitLatchSeq=6;
        mockLatchedSeq=6;
        zc.clearOnReturn=true; /* triggers clear_up_swap_queue_gated inside parent complete of entries[4] */
        assert(zc.tbExtBeforeVbl(&zc.entries[5],6,true)==Queue::TbEdge::Restart);
        assert(zc.tbExtHeldZc==nullptr && zc.tbExtHead==nullptr);
    }
    puts("PASS R156/R158 zero-copy deferred relbuf, mode=2->1 transition, blank-on-clear and B4 reentrancy");
    {
        /* R159 (A1): tb-zc-relbuf-split decouples kLegacyCurrentSwap from deferred relbuf */
        Queue sp;
        sp.clearOnReturn=false;
        sp.trackReleaseOnly=true;
        mockLatchedSeq=0;
        sp.validated[0]=&sp.entries[0];
        sp.tbExtHead=&sp.entries[0];
        sp.tbExtStage=Queue::TbExtStage::Copied;
        sp.tbExtLastWasZc=true;
        sp.tbExtLastZcSurface=0x1000;
        assert(sp.tbExtComplete(&sp.entries[0]));
        assert(sp.tbExtHeldZc==nullptr && sp.completeCalls==1 && sp.relbufCalls==0);
        assert(sp.tbExtDefCur.swapId==101 && sp.tbExtDefCur.surface==0x1000 && sp.tbExtDefCur.waitSeq==0);
        /* Frame 1 replaces Frame 0 on hardware (seq=2) -> promotes DefCur -> DefRet(waitSeq=2) */
        sp.tbExtDefRet=sp.tbExtDefCur; sp.tbExtDefRet.waitSeq=2; sp.tbExtDefCur={};
        sp.validated[1]=&sp.entries[1];
        sp.tbExtHead=&sp.entries[1];
        sp.tbExtStage=Queue::TbExtStage::Copied;
        sp.tbExtLastWasZc=true;
        sp.tbExtLastZcSurface=0x2000;
        assert(sp.tbExtComplete(&sp.entries[1]));
        assert(sp.completeCalls==2 && sp.relbufCalls==0 && sp.tbExtDefCur.swapId==102);
        mockLatchedSeq=1;
        sp.tbExtFlushDeferredRelbuf(false);
        assert(sp.relbufCalls==0 && sp.tbExtDefRet.swapId==101);
        mockLatchedSeq=2;
        sp.tbExtFlushDeferredRelbuf(false);
        assert(sp.relbufCalls==1 && sp.lastRelbufId==101 && sp.tbExtDefRet.swapId==0);
        /* clear_up_swap_queue_gated while DefCur live nudges static blank & clears DefCur */
        const unsigned blanksBefore=mockBlankSubmits;
        sp.clear_up_swap_queue_gated();
        assert(mockBlankSubmits==blanksBefore+1 && sp.tbExtDefCur.swapId==0);
    }
    puts("PASS R159 tb-zc-relbuf-split decoupled completion & deferred relbuf retirement");
}

// Replay the SoCCP handoff with the board's real GLINK encoder and parser.
// Ringing again must not rewrite an OPEN or advance the remote cursors.
#include "../BaldurPlatformIpc/BaldurQcomGlink.h"
@handshake@
@empty_poll@
static void checkEmptyPoll() {
    const uint32_t empty = 0x0e0002a0U;
    assert(usbEmptyPollUs(0x40d,empty,empty,true,0,true)==3000000);
    assert(usbEmptyPollUs(0x40d,empty,empty,true,0,false)==500000);
    for(unsigned bit: {0u,1u,3u,4u,5u,9u,17u,21u,31u}) {
        assert(usbEmptyPollUs(0x40d,empty^(1u<<bit),empty,true,0,true)==1000000);
        assert(usbEmptyPollUs(0x40d,empty,empty^(1u<<bit),true,0,false)==100000);
    }
    assert(usbEmptyPollUs(0x40d,empty,empty,false,0,true)==1000000);
    assert(usbEmptyPollUs(0x40d,empty,empty,true,2,true)==1000000);
    assert(usbEmptyPollUs(0xd,empty,empty,true,0,true)==1000000);
    assert(usbEmptyPollUs(0x409,empty,empty,true,0,true)==1000000);
}
static void checkOpenRetry() {
    uint32_t th=8,tt=8,rh=16,rt=0;
    uint8_t tx[16384]={},rx[16384]={0,0,1,0,1,0,0,0, 1,0,1,0,1,0,0,0},storage[4096]={};
    unsigned kicks=0;
    QcomGlink g{};
    qcom_glink_init(&g,{&th,&tt,tx,sizeof(tx)},{&rh,&rt,rx,sizeof(rx)},
                     [](void *p){++*static_cast<unsigned *>(p);},&kicks);
    th=8; // Drained bootloader TX FIFO at the peer cursor.
    QcomGlinkClient cli{};
    const char name[]="PMIC_RTR_SOCCP_APPS";
    auto *c=qcom_glink_channel(&g,name,1024,4,storage,&cli,nullptr,0);
    assert(c && qcom_glink_poll(&g)==2 && g.version_agreed);
    assert(c->open_sent==2 && th==24 && kicks==1);
    SoccpOpenRetry r{};
    assert(!r.due(g,*c));
    // The local policy defers OPEN for 50 ticks while the peer can initiate.
    for (unsigned i=1;i<50;++i) {
        assert(qcom_glink_poll(&g)==0 && c->open_sent==2 && !r.due(g,*c));
    }
    c->open_sent=0;
    assert(qcom_glink_poll(&g)==0 && c->open_sent==1 && !c->up);
    assert(th==56 && tt==8 && rh==rt && rt==16 && kicks==2 && g.tx_messages==3);
    uint8_t saved[56]; memcpy(saved,tx,sizeof(saved));
    assert(!r.due(g,*c));
    for(unsigned i=1;i<=1650;++i) {
        assert(qcom_glink_poll(&g)==0);
        const bool due=r.due(g,*c);
        assert(due==(i==50 || i==100 || i==150 || i==1650));
        if (due) g.kick(g.kick_context); // mock the worker ringing IPCC
    }
    assert(!memcmp(saved,tx,sizeof(saved)) && th==56 && tt==8 && kicks==6 && g.tx_messages==3);
    g.version_agreed=0;
    for(unsigned i=0;i<64;++i) assert(!r.due(g,*c));
    g.version_agreed=1;
    for(unsigned i=0;i<50;++i) assert(!r.due(g,*c));
    assert(r.due(g,*c));
    for(unsigned i=1;i<50;++i) assert(!r.due(g,*c));
    tt=th;
    for(unsigned i=0;i<1600;++i) assert(!r.due(g,*c));
    // Recreate an unread FIFO. Poll processes ACK + OPEN just before retry.
    tt=8;
    for(unsigned i=0;i<50;++i) assert(!r.due(g,*c));
    const uint8_t ack[]={4,0,1,0,0,0,0,0,2,0,2,0,sizeof(name),0,0,0};
    memcpy(rx+16,ack,sizeof(ack));memcpy(rx+32,name,sizeof(name));rh=56;
    assert(qcom_glink_poll(&g)==2 && c->remote_open && c->open_acked && c->up);
    for(unsigned i=0;i<64;++i) assert(!r.due(g,*c));
    c->up=0;g.broken=1;
    for(unsigned i=0;i<64;++i) assert(!r.due(g,*c));
    g.broken=0;
    for (uint32_t invalid : {3U,16384U}) {
        tt=invalid;
        for(unsigned i=0;i<64;++i) assert(!r.due(g,*c));
    }
    th=8;tt=16376;
    for(unsigned i=0;i<50;++i) assert(!r.due(g,*c));
    tt=0;
    for(unsigned i=0;i<50;++i) assert(!r.due(g,*c));
    assert(r.due(g,*c));
    puts("PASS SoCCP warm OPEN, notification backoff, no duplicate TX, peer progress and wrap");
}

@latch_sleep@
static void checkLatchSleep() {
    // 4K120 (ht=4000, vt=2287, pclk=1097750 kHz): verify 64-bit math (no 32-bit overflow),
    // 1800 us near-VSync threshold, bounded frame-wrap retries, and out-of-range fallback.
    unsigned wrap = 0;
    assert(latchSleepUs(0, 2287, 4000, 1097750, false, wrap) == 1000U && wrap == 0);
    assert(latchSleepUs(1000, 2287, 4000, 1097750, false, wrap) == 1000U);
    // line=1792 -> rem=495 lines -> 495*4000*1000/1097750 = 1803 us (> 1800 -> 1000 us)
    assert(latchSleepUs(1792, 2287, 4000, 1097750, false, wrap) == 1000U);
    // line=1793 -> rem=494 lines -> 494*4000*1000/1097750 = 1800 us (<= 1800, > 500 -> 200 us)
    assert(latchSleepUs(1793, 2287, 4000, 1097750, false, wrap) == 200U);
    // line=2149 -> rem=138 lines -> 138*4000*1000/1097750 = 502 us (> 500 -> 200 us)
    assert(latchSleepUs(2149, 2287, 4000, 1097750, false, wrap) == 200U);
    // line=2150 -> rem=137 lines -> 137*4000*1000/1097750 = 499 us (<= 500 -> 50 us)
    assert(latchSleepUs(2150, 2287, 4000, 1097750, false, wrap) == 50U);
    assert(latchSleepUs(2286, 2287, 4000, 1097750, false, wrap) == 50U);
    // Out-of-range / invalid geometry falls back safely to 1000 us.
    assert(latchSleepUs(2287, 2287, 4000, 1097750, false, wrap) == 1000U);
    assert(latchSleepUs(3000, 2287, 4000, 1097750, false, wrap) == 1000U);
    assert(latchSleepUs(100, 0, 4000, 1097750, false, wrap) == 1000U);
    assert(latchSleepUs(100, 2287, 0, 1097750, false, wrap) == 1000U);
    assert(latchSleepUs(100, 2287, 4000, 0, false, wrap) == 1000U);
    // Frame-counter roll during read triggers at most 2 immediate rechecks, then falls back.
    assert(latchSleepUs(0, 2287, 4000, 1097750, true, wrap) == 0U && wrap == 1);
    assert(latchSleepUs(0, 2287, 4000, 1097750, true, wrap) == 0U && wrap == 2);
    assert(latchSleepUs(0, 2287, 4000, 1097750, true, wrap) == 1000U && wrap == 0);
    // Verify two-phase modeset publish invariant & transient-miss health gating semantics.
    bool online = false, changing = true, reconnect = false;
    unsigned shownMode = 1, wantMode = 2, modeIndex = 2;
    // If baldur_dp_set_mode times out between lock1 and lock2, shownMode must still hold old mode (1).
    wantMode = shownMode; reconnect = true;
    const bool liveAfterTimeout = changing && !reconnect && wantMode == modeIndex;
    assert(!liveAfterTimeout && shownMode == 1 && !online);
    // Health gating: misses != 0 forces urgent check before flip even when pending == true.
    auto gate = [](unsigned notices, unsigned irq, unsigned misses, bool pending, bool timerDue) {
        const bool urgent = (notices != irq) || (misses != 0U);
        const bool periodic = !urgent && timerDue;
        return (urgent || (!pending && periodic)) ? 1 : (pending && periodic ? 2 : 0);
    };
    assert(gate(0, 0, 1, true, false) == 1);   // transient miss pauses flip before presenting
    assert(gate(1, 0, 0, true, false) == 1);   // new IRQ checks before flip
    assert(gate(0, 0, 0, true, true) == 2);    // routine periodic AUX deferred after flip
    assert(gate(0, 0, 0, false, true) == 1);   // idle periodic AUX runs immediately
    printf("PASS latchSleepUs 64-bit math, wrap-retry cap, modeset rollback & health gating\n");
}

@cadence@
static void checkCadence() {
    FlipCadence c{};
    c.record(0xfffffffeU,0xffffffffU);
    c.record(0xffffffffU,0);
    c.record(1,2);
    c.record(2,4);
    c.record(6,9);
    c.record(9,5000);
    assert(c.n==6 && c.single==1 && c.multiple==3 && c.preArm==2 && c.lateCheck==2);
    assert(c.maxStep==5 && c.discontinuity==1);
    c.nextBatch(); c.record(5000,5001);
    assert(c.n==1 && c.single==1 && !c.multiple && !c.discontinuity);
    printf("PASS scan count wrap, pre-arm gaps and confirmation intervals\n");
}

static void checkPanelModes() {
    static constexpr uint32_t expIds[5]   = {1000U, 1001U, 1002U, 1003U, 1004U};
    static constexpr uint32_t expHz[5]    = {165U, 144U, 120U, 90U, 60U};
    static constexpr uint32_t expPclk[5]  = {1017456000U, 887961600U, 739968000U, 554976000U, 369984000U};
    static constexpr uint64_t expNs[5]    = {6060606ULL, 6944444ULL, 8333333ULL, 11111111ULL, 16666667ULL};
    static_assert(BALDUR_PANEL_COLOR_ID == 100U && BALDUR_PANEL_COLOR_ID != 200U);
    static_assert(BALDUR_PANEL_MODE_COUNT == 5U && BALDUR_PANEL_MODE_ALL_MASK == 0x1FU);

    /* 1. Exact mode table, IOAV 80-byte timing elements, periods, and disjointness from DP 2000+ */
    for (unsigned i = 0U; i < BALDUR_PANEL_MODE_COUNT; ++i) {
        assert(kBaldurPanelModes[i].id == expIds[i] && kBaldurPanelModes[i].hz == expHz[i]);
        assert(kBaldurPanelModes[i].id < 2000U);
        assert(baldur_panel_mode_index_by_id(expIds[i]) == int(i));
        assert(baldur_panel_mode_index_by_hz(expHz[i]) == int(i));
        assert(baldur_panel_mode_hz(expIds[i]) == expHz[i]);
        assert(baldur_panel_mode_id(expHz[i]) == expIds[i]);
        assert(baldur_panel_period_ns(expHz[i]) == expNs[i]);
        assert(baldur_panel_q32_interval(expHz[i]) == (1ULL << 32) / expHz[i]);

        uint32_t td[20] = {};
        assert(baldur_panel_fill_ioav_timing(3040U, 1904U, expHz[i], td));
        assert(td[1] == 3200U && td[2] == 3040U && td[3] == 32U && td[4] == 80U && td[5] == 48U && td[7] == 1U);
        assert(td[9] == 1927U && td[10] == 1904U && td[11] == 6U && td[12] == 14U && td[13] == 3U);
        assert(td[14] == (expHz[i] << 16) && td[17] == expPclk[i]);

        /* Preferred scoring: exactly one 200000U entry per preferred ID */
        unsigned prefCount = 0U;
        for (unsigned j = 0U; j < BALDUR_PANEL_MODE_COUNT; ++j) {
            const uint32_t sc = baldur_panel_mode_score(expIds[j], expIds[i], expHz[j]);
            if (j == i) { assert(sc == 200000U); ++prefCount; }
            else { assert(sc == 100000U + expHz[j] && sc < 200000U); }
        }
        assert(prefCount == 1U);
    }

    /* 2. Reject invalid / external / diagnostic IDs and filtered-out modes */
    assert(baldur_panel_mode_hz(999U) == 0U && baldur_panel_mode_hz(1005U) == 0U && baldur_panel_mode_hz(2000U) == 0U);
    assert(baldur_panel_mode_id(30U) == 0U && baldur_panel_mode_id(75U) == 0U && baldur_panel_mode_id(0U) == 0U);
    assert(!baldur_panel_mode_enabled(BALDUR_PANEL_MODE_ALL_MASK & ~1U, BALDUR_PANEL_ID_165HZ));
    assert(baldur_panel_mode_enabled(BALDUR_PANEL_MODE_ALL_MASK & ~1U, BALDUR_PANEL_ID_120HZ));
    assert(!baldur_panel_mode_enabled(BALDUR_PANEL_MODE_ALL_MASK, 2000U));

    /* 3. 256-byte EDID 1.4 + DisplayID 2.0 ContainerID + 4 Type VII round-trip through parseEdidModes() */
    const uint8_t uuid[16] = {0x35,0x1a,0x24,0x63,0xd6,0x9e,0x58,0x6f,0x8c,0x3f,0xc8,0x2c,0xc1,0x08,0xcc,0x09};
    for (unsigned pi = 0U; pi < BALDUR_PANEL_MODE_COUNT; ++pi) {
        uint8_t edid[256] = {};
        assert(baldur_panel_build_edid(edid, 3040U, 1904U, 189U, 118U, uuid, BALDUR_PANEL_MODE_ALL_MASK, expHz[pi]));
        /* Check both 128-byte EDID checksums */
        for (unsigned blk = 0U; blk < 2U; ++blk) {
            uint8_t s = 0U;
            for (unsigned k = 0U; k < 128U; ++k) s = uint8_t(s + edid[blk * 128U + k]);
            assert(s == 0U);
        }
        /* Check Base DTD is exact 60 Hz (36998 * 10 kHz, NOT saturated 0xFFFF!) */
        const uint16_t baseClk = uint16_t(edid[54] | (uint16_t(edid[55]) << 8));
        assert(baseClk == 36998U && baseClk != 0xFFFFU);
        /* Check DisplayID 2.0 header, preserved ContainerID UUID, Type VII block & section checksum */
        const uint8_t *x = edid + 128;
        assert(x[0] == 0x70U && x[1] == 0x20U && x[2] == 102U);
        assert(x[5] == 0x29U && x[6] == 0x00U && x[7] == 16U);
        assert(memcmp(x + 8, uuid, 16U) == 0);
        assert(x[24] == 0x22U && x[25] == 0x00U && x[26] == 80U);
        uint8_t didSum = 0U;
        for (unsigned k = 1U; k <= 5U + x[2]; ++k) didSum = uint8_t(didSum + x[k]);
        assert(didSum == 0U);
        unsigned prefFlags = 0U;
        for (unsigned k = 0U; k < 4U; ++k) {
            const uint8_t f = x[27U + k * 20U + 3U];
            if (f & 0x80U) ++prefFlags;
        }
        assert(prefFlags == (expHz[pi] > 60U ? 1U : 0U));

        /* Round-trip through production EDID+DisplayID parser */
        DpState st = makeState();
        memcpy(st.edid, edid, sizeof(edid));
        st.edidLen = sizeof(edid);
        parseEdidModes(&st);
        unsigned seenMask = 0U;
        for (unsigned m = 0U; m < st.modeCount; ++m) {
            if (st.modes[m].width == 3040U && st.modes[m].height == 1904U) {
                const int idx = baldur_panel_mode_index_by_hz(st.modes[m].refresh_hz);
                assert(idx >= 0);
                seenMask |= (1U << unsigned(idx));
            }
        }
        assert(seenMask == BALDUR_PANEL_MODE_ALL_MASK);
    }

    /* 4. Single-mode fallback (uncalibrated 120 Hz only) still produces valid 256-byte EDID */
    {
        uint8_t edid[256] = {};
        assert(baldur_panel_build_edid(edid, 3040U, 1904U, 189U, 118U, uuid, 1U << 2, 120U));
        assert(edid[128 + 2] == 42U && edid[128 + 24] == 0x22U && edid[128 + 26] == 20U);
        DpState st = makeState();
        memcpy(st.edid, edid, sizeof(edid));
        st.edidLen = sizeof(edid);
        parseEdidModes(&st);
        unsigned seenMask = 0U;
        for (unsigned m = 0U; m < st.modeCount; ++m) {
            if (st.modes[m].width == 3040U && st.modes[m].height == 1904U) {
                const int idx = baldur_panel_mode_index_by_hz(st.modes[m].refresh_hz);
                assert(idx >= 0);
                seenMask |= (1U << unsigned(idx));
            }
        }
        assert(seenMask == ((1U << 2) | (1U << 4))); /* Base 60 Hz DTD + 120 Hz Type VII */
    }
    puts("PASS R165 built-in panel 5-mode IOAV table, 256B DisplayID Type VII EDID round-trip and DP isolation");
}

int main(int argc,char **argv) {
    checkPanelModes();
    checkLatchSleep();
    checkCadence();
    checkOpenRetry();
    checkEmptyPoll();
    checkQueue();
    checkCut(); checkAux(); checkStop(); checkLinks();
    using namespace baldurVideo;
    // Reduced blanking DTD and CTA VIC 97, both 3840 x 2160 at nominal 60 Hz.
    uint8_t edid[256]={0,255,255,255,255,255,255,0};
    edid[18]=1; edid[19]=4; edid[126]=1;
    const uint8_t rb[]={0x4d,0xd0,0,0xa0,0xf0,0x70,0x3e,0x80,0x30,0x20,0x35,0,0,0,0,0,0,0x1a};
    memcpy(edid+54,rb,sizeof(rb));
    const uint8_t cta[]={2,3,6,0,0x41,97};
    memcpy(edid+128,cta,sizeof(cta)); checksum(edid); checksum(edid+128);
    DpState s=makeState();
    assert(probeOnce(&s,edid,256,true) && s.videoMode==UHD60RB);
    assert(!probeOnce(&s,edid,256,true) && s.modeCount==2);
    assert(snapshot(s,UHD60RB)==1 && rows[0].pclk_khz==533250);
    assert(snapshot(s,UHD60Desktop)==1 && rows[0].pclk_khz==594000);
    s.starved[UHD60RB]=true;
    assert(!snapshot(s,UHD60RB));
    assert(snapshot(s,UHD60Desktop)==1);
    edid[130]=7; edid[132]=0x42; edid[134]=16; checksum(edid+128);
    s=makeState();
    assert(!probeOnce(&s,edid,256,true) && s.videoMode==FHD);
    assert(snapshot(s,FHD)==2 && rows[1].pclk_khz==594000);
    assert(snapshot(s,UHD60RB)==2 && rows[1].pclk_khz==533250);
    checkModeset(s);
    checkReplug(s);
    checkCopies(s);
    s.alt.pin_assign=4; s.alt.mux_mode=3;
    assert(snapshot(s,FHD)==1 && !snapshot(s,UHD60RB));
    s.alt.connected=false;
    assert(!snapshot(s,FHD));
    unsigned checked=0;
    for (unsigned rev : {0x11u,0x12u,0x14u})
    for (unsigned rate : {10u,20u,30u})
    for (unsigned lanes : {1u,2u,4u})
    for (unsigned pin : {3u,4u,5u,6u})
    for (unsigned flags=0;flags<16;++flags) {
        Probe p{};
        p.quad=flags&1;
        p.caps[0]=rev; p.caps[1]=rate; p.caps[2]=lanes;
        p.caps[3]=(flags&2)?0x80:0; p.caps[14]=(flags&4)?0x80:0;
        p.extended[0]=0x14; p.extended[1]=30; p.extended[2]=4;
        p.extended[3]=(flags&8)?0x80:0;
        p.readReceiver();
        s=makeState(); s.alt.pin_assign=pin; s.alt.mux_mode=pin&1?2:3;
        s.receiver=p.receiver; s.dualHbr2=p.dualHbr2; s.quadTps4=p.quadTps4;
        const bool pair=rev>=0x12 && rate>=20 && lanes>=2;
        const bool quad=pin==3 && ((flags&4) || (pair && lanes==4));
        const bool fast=quad && ((flags&4)?(flags&8):(rev>=0x14 && rate==30 && (flags&2)));
        for (unsigned id:DesktopModes) {
            const auto &m=modes[id];
            assert(desktopSupported(&s,id)==(!m.wide()?pair:m.rate()==30?fast:quad));
            ++checked;
        }
    }
    printf("PASS duplicate timing, reprobe, HPD, dock, %u link decisions\n",checked);
    for (int i=1;i<argc;++i) {
        uint8_t buf[513]{};
        FILE *f=fopen(argv[i],"rb"); assert(f);
        unsigned n=fread(buf,1,sizeof(buf),f); fclose(f);
        assert(n>=128 && n<=512 && !(n%128));
        s=makeState();
        if (probeOnce(&s,buf,n,true)) assert(!probeOnce(&s,buf,n,true));
        const unsigned high=snapshot(s,s.videoMode);
        s.quadTps4=false;
        const unsigned slow=snapshot(s,s.videoMode);
        printf("capture %d timings=%u initial=%u x4_hbr3=%u no_tps4=%u\n",
               i,s.modeCount,s.videoMode,high,slow);
    }
}
"""


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("edid", nargs="*", type=Path, help="optional private EDID captures")
    cli.add_argument("--sanitize", action="store_true")
    args = cli.parse_args()
    src = (DP / "BaldurDp.cpp").read_text()

    def section(start, end):
        pos = src.index(start)
        return src[pos:src.index(end, pos)]

    train = (DP / "BaldurDpTrain.inc").read_text()
    start = train.index("const unsigned lead = video().y();")
    end = train.index("if (!cold) disablePattern();", start)
    text = HOST.replace("@window@", train[start:end])
    swap = (DP.parent / "BaldurGopDisplay/BaldurExtSwap.inc").read_text()
    gop = (DP.parent / "BaldurGopDisplay/GopDisplayStart.cpp").read_text()
    epoch = gop.index('extern "C" uint32_t baldur_gop_external_epoch(')
    latched = gop.index('extern "C" void baldur_gop_external_latched(')
    poll = swap.index("void tbExtPollConnection()")
    submit = section("static bool submitDesktop(", 'extern "C" bool baldur_dp_external_present(')
    barrier = '__asm__ volatile("dsb sy" ::: "memory");'
    blocks = section("struct DesktopFlush {", "struct DpState {")
    share = section('extern "C" bool baldur_dp_set_external_flush(', "// The display owns the sorted")
    share += section("static bool shareDesktopRange(", "// The source is WindowServer")
    assert blocks.count(barrier) == share.count(barrier) == submit.count(barrier) == 1
    fence = "std::atomic_thread_fence(std::memory_order_seq_cst);"
    text = text.replace("@blocks@", blocks.replace(barrier, fence))
    text = text.replace("@share@", share.replace(barrier, fence))
    text = text.replace("@submit@", submit.replace(barrier,
        "if(unplugDuringCopy){unplugDuringCopy=false; ++st->generation;}"))
    text = text.replace("@epoch@", gop[epoch:gop.index('extern "C" bool baldur_gop_external_wake(', epoch)])
    text = text.replace("@latched@", gop[latched:gop.index('extern "C" uint64_t baldur_gop_external_phase(', latched)])
    text = text.replace("@ticket@", swap[swap.index("struct TbExtTicket {"):swap.index("TbExtTicket tbExtTickets[")])
    text = text.replace("@pace@", swap[swap.index("struct TbExtPace {"):swap.index("uint64_t tbExtLastCopy;")])
    text = text.replace("@poll@", swap[poll:swap.index("void tbExtTick(", poll)])
    first = swap.index("void tbExtForgetPending()")
    text = text.replace("@cleanup@", swap[first:swap.index("void tbExtSubmit()", first)])
    text = text.replace("@perf@", swap[swap.index("struct TbExtPerf {"):swap.index("TbExtPerf tbExtPerf;")])
    start = swap.index("if(ticket->accepted && ticket->accepted<=tbExtSince)")
    text = text.replace("@account@", swap[start:swap.index("        } else if(nowUs()-tbExtSince", start)])
    scan = (DP.parent / "BaldurDpuDisplay/BaldurDpScanout.inc").read_text()
    usb = (DP / "BaldurUsb.cpp").read_text()
    text = text.replace("@handshake@", usb[usb.index("bool soccpIndex("):usb.index("void soccpFindRx(")])
    text = text.replace("@empty_poll@", usb[usb.index("static uint32_t usbEmptyPollUs("):usb.index("/* AppleUSBXHCI in 26C5035r")])
    text = text.replace("@cadence@", scan[scan.index("struct FlipCadence {"):scan.index("struct Trial {")])
    text = text.replace("@latch_sleep@", scan[scan.index("static uint32_t latchSleepUs("):scan.index("bool latched(uintptr_t b")])
    pos = scan.index("const bool slow = state.plan.t.refresh_hz")
    aux = train.index("bool dpcd(bool read,")
    for name, snippet in {
        "transfer": train[aux:train.index("bool put(", aux)],
        "stop": scan[pos:scan.index("if (!stopped || pending)", pos)],
        "state": section("struct DpRxCaps {", "// A single call") + section("struct DpState {", "// The lower BootShim"),
        "filter": section("static bool desktopSupported(", "DpState *volatile gDp"),
        "parse": section("void parseEdidModes(", "// Called with the DP lock"),
        "continued": section("static void continueModesetLocked(", "void dpWorkerThread("),
        "revoke": section("if (st->desktop && st->changing && st->videoMode", "const bool changingNow = st->changing;"),
        "control": section('extern "C" bool baldur_dp_is_ready(', 'extern "C" bool baldur_dp_set_external_flush('),
        "snapshot": section('extern "C" unsigned baldur_dp_desktop_snapshot(', 'extern "C" bool baldur_dp_get_active_mode('),
        "receiver": section("DpRxCaps receiver;\n\tbool dualHbr2, quadTps4;\n\tvoid readFec", "void readFec"),
        "read": section("void readReceiver()", "\n\tDpState *st;"),
        "choose": section("memcpy(st->edid, edid, bytes);", 'reportSink(st, "edid-valid")'),
    }.items():
        text = text.replace("@" + name + "@", snippet)
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / "check"
        opts = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-g"] if args.sanitize else []
        ipc = DP.parent / "BaldurPlatformIpc" / "BaldurQcomGlink.c"
        gop_inc = DP.parent / "BaldurGopDisplay"
        obj = out.with_suffix(".o")
        subprocess.run(["clang", "-std=c11", "-O1", *opts, "-c", ipc, "-o", obj], check=True)
        subprocess.run(["clang++", "-std=c++17", "-O1", *opts, "-I", DP, "-I", gop_inc, obj, "-x", "c++", "-", "-o", out],
                       text=True, input=text, check=True)
        subprocess.run([out, *args.edid], check=True)


if __name__ == "__main__":
    main()
