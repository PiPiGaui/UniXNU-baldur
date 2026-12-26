#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the BALDUR macOS 27 GopFramebuffer display archive (pl21).

The macOS 27 (26C5035r) `IOMobileFramebufferLegacy` is a prelinked kext class, so
this board cannot bind it the way the iPadOS recipe does (fixed collection
addresses plus a slide): XnuPrelink re-lays Apple kext text in this fileset, and
none of the 483 vtable targets in the reviewed fixture sit at their fixture
address in our own `kernel.macho` (verified by scripts/check-gop-display-abi.py).
What is stable is the *shape*: 483 authenticated vtable slots, 272 of them
IOService's, their diversities, the 0x23a0 instance extent and the field offsets.

So the generated subclass owns all 211 legacy slots (25 real overrides, 186 guards),
declares every one of them under a name whose pointer-authentication discriminator
is the original slot's diversity, and at boot adopts the live original vtable entry
for every slot the backend does not own. No original code address, symbol or vtable
is referenced at build time; package/GopDisplayStart.cpp resolves the live metaclass
by name and derives the live vtable from it.

Boot-arg `baldur-gop=1` gates all of it: without it
`native_baldur_gop_display_start` returns before touching the registry, so
baldur-live-log keeps its console and nothing else changes.
"""
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
from baldur_archive_util import (  # noqa: E402
    build_compile_cmd,
    coalesce_weak_for_fixup_chains,
    defer_constructor,
    pack_archive_and_invalidate,
    resolve_context,
    sha256_file,
)

FIXTURE = 'legacy-display-26C5035r.json'
DISPLAY_SOURCE = 'NativeLegacyDisplay.cpp'
# Kernelcache the reviewed 483-slot IOMobileFramebufferLegacy ABI fixture was
# extracted from (macOS 27.3 26C5035r). Format 2 pins its sources in unixnu.lock
# and ships no upstream.lock.json, so the fixture is checked against this value.
FIXTURE_KERNELCACHE_SHA256 = 'd1003b5143ffd88439b4d45b6017f587171cfe6855660bed05370a2ea5db9fe9'

# Four macOS-gated family slots (setNotifyTagMaskGated 318, supportedFrameInfo 320,
# factoryPortal 361, executeFactoryConfigurations 362) are rebound by XnuPrelink to a
# single native function, so their live entry carries that function's discriminator.
REBOUND_SLOTS = (318, 320, 361, 362)
# Base-slot methods this backend overrides. They are located in the compiled
# NativeLegacyDisplay vtable (a missing one fails the audit below) and exported
# as BALDUR_GOP_SLOT_<NAME>, because the runtime overlay must install them too:
# with only the 25 legacy methods copied, the live family entries stayed at
# these slots and nothing ever reached NativeLegacyDisplay::start().
IOSERVICE_SLOTS = ('start', 'stop', 'free', 'setPowerState', 'newUserClient', 'registerService')


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def revision(path):
    top = Path(subprocess.check_output(
        ['git', '-C', str(path), 'rev-parse', '--show-toplevel'], text=True).strip()).resolve()
    if top != path.resolve():
        raise SystemExit(f'Initialize the pinned component before native build: {path}')
    return subprocess.check_output(['git', '-C', str(path), 'rev-parse', 'HEAD'], text=True).strip()


def helper(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def object_layout(data):
    """Sections and symbols of an arm64e relocatable object."""
    magic, _cpu, _subtype, kind, count = struct.unpack_from('<5I', data)
    if magic != 0xfeedfacf or kind != 1:
        raise SystemExit('not a relocatable 64-bit Mach-O object')
    sections, symbols, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<II', data, offset)
        if command == 0x19:
            segment = data[offset + 8:offset + 24].rstrip(b'\0').decode()
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            for index in range(nsects):
                section = offset + 72 + index * 80
                name = data[section:section + 16].rstrip(b'\0').decode()
                segname = data[section + 16:section + 32].rstrip(b'\0').decode() or segment
                sva, vsize, fileoff = struct.unpack_from('<QQI', data, section + 32)
                reloff, nreloc = struct.unpack_from('<2I', data, section + 56)
                sections.append({'segment': segname, 'name': name, 'va': sva, 'size': vsize,
                                 'fileoff': fileoff, 'reloff': reloff, 'nreloc': nreloc})
        elif command == 0x2:
            symoff, nsyms, stroff, _ = struct.unpack_from('<4I', data, offset + 8)
            for index in range(nsyms):
                entry = symoff + index * 16
                string, ntype, nsect, _desc, value = struct.unpack_from('<IBBHQ', data, entry)
                name = data[stroff + string:data.index(b'\0', stroff + string)].decode()
                symbols.append({'name': name, 'type': ntype, 'section': nsect, 'value': value})
        offset += size
    return sections, symbols


def object_vtable(data, sections, symbols, vtable_symbol, count):
    """[(target symbol, discriminator)] of the first count entries of the named vtable."""
    va = next(symbol['value'] for symbol in symbols if symbol['name'] == vtable_symbol)
    section = next(s for s in sections if s['va'] <= va < s['va'] + s['size'])
    entries = {}
    for index in range(section['nreloc']):
        offset, bits = struct.unpack_from('<2I', data, section['reloff'] + index * 8)
        if bits >> 28 == 11 and (bits >> 25) & 3 == 3 and (bits >> 27) & 1:
            word = struct.unpack_from('<Q', data, section['fileoff'] + offset)[0]
            entries[section['va'] + offset] = (symbols[bits & 0xffffff]['name'], (word >> 32) & 0xffff)
    return [entries.get(va + 16 + i * 8) for i in range(count)]


def demangled_label(symbol, class_name='NativeLegacyDisplay'):
    """Method label of `_ZN18NativeLegacyDisplay...` or None for another symbol."""
    marker = f'{len(class_name)}{class_name}'
    if not symbol.startswith(f'__ZN{marker}'):
        return None
    rest = symbol[len('__ZN') + len(marker):]
    digits = ''
    for character in rest:
        if not character.isdigit():
            break
        digits += character
    if not digits:
        return None
    length = int(digits)
    return rest[len(digits):len(digits) + length]


def generate_traits(path, abi, owned_slots, ioservice_slots, compiled_base, diversities):
    """Emit the traits header/arrays in the *compiled* vtable index space.

    The fixture is an macOS 26C5035r IOMobileFramebufferLegacy vtable (272
    IOService slots + 211 family slots). A target whose IOService exposes a
    shorter vtable (iPadOS 27.0.1 = 168 slots) keeps the identical family
    layout, shifted down by the base difference; every runtime slot constant
    and diversity entry must follow the compiled object, not the fixture.
    """
    offsets = (('SURFACE_DESCRIPTOR', 0x30, 8), ('SURFACE_WIDTH', 0x58, 8),
               ('SURFACE_HEIGHT', 0x60, 8), ('SURFACE_STRIDE', 0x68, 8),
               ('SURFACE_FORMAT', 0x80, 4), ('SURFACE_PLANES', 0x98, 4))
    fixture_base = abi['base_slots']
    lines = [
        '// SPDX-License-Identifier: BSD-2-Clause-Patent',
        f'// Generated from {FIXTURE} by scripts/build-baldur-gop-display.py. Do not edit.',
        '#pragma once',
        f'#define BALDUR_GOP_INSTANCE_SIZE 0x{int(abi["instance_size"], 16):x}u',
        f'#define BALDUR_GOP_BASE_SLOTS {fixture_base}u',
        f'#define BALDUR_GOP_COMPILED_BASE {compiled_base}u',
        f'#define BALDUR_GOP_SLOT_COUNT {compiled_base + len(abi["slots"]) - fixture_base}u',
        # Source constants such as legacyEntry<Fn>(423) are fixture slot numbers;
        # map them to the compiled table's slot for this target IOService.
        f'#define BALDUR_GOP_LEGACY_SLOT(n) ((n) >= {fixture_base}u ? '
        f'(BALDUR_GOP_COMPILED_BASE + ((n) - {fixture_base}u)) : (n))',
        f'#define BALDUR_GOP_METACLASS_VA 0x{int(abi["bindings"]["__ZN25IOMobileFramebufferLegacy10gMetaClassE"], 16):x}ull',
        f'#define BALDUR_GOP_VTABLE_VA 0x{int(abi["vtable"], 16):x}ull',
    ]
    for name, value, width in offsets:
        lines.append(f'#define BALDUR_GOP_{name} 0x{value:x}u')
        lines.append(f'#define BALDUR_GOP_{name}_WIDTH {width}u')
    for name, slot in sorted(ioservice_slots.items()):
        lines.append(f'#define BALDUR_GOP_SLOT_{name.upper()} {slot}u')
    lines += [
        f'#define BALDUR_GOP_OWNED_COUNT {len(owned_slots)}u',
        'extern "C" const unsigned baldur_gop_owned_slots[BALDUR_GOP_OWNED_COUNT];',
        'extern "C" const unsigned short baldur_gop_slot_diversity[BALDUR_GOP_SLOT_COUNT];',
        '',
    ]
    path.write_text('\n'.join(lines))

    source = [
        '// SPDX-License-Identifier: BSD-2-Clause-Patent',
        f'// Generated from {FIXTURE} by scripts/build-baldur-gop-display.py. Do not edit.',
        '#include "GopDisplayTraits.h"',
        f'extern "C" const unsigned baldur_gop_owned_slots[{len(owned_slots)}] = {{',
        '    ' + ', '.join(str(slot) for slot in owned_slots),
        '};',
        f'extern "C" const unsigned short baldur_gop_slot_diversity[{len(diversities)}] = {{',
    ]
    values = diversities
    for start in range(0, len(values), 16):
        source.append('    ' + ', '.join(f'0x{value:04x}' for value in values[start:start + 16]) + ',')
    source += ['};', '']
    (path.parent / 'GopDisplayTraits.cpp').write_text('\n'.join(source))


def generate_abi_header(path, abi):
    display, request, notify = abi['display'], abi['request'], abi['notify']
    by_slot = {slot: name for name, slot in abi['methods'].items()}
    prototypes = abi['prototypes']
    first, count = abi['base_slots'], len(abi['slots'])
    leaf_slots = [slot for slot in range(first, count) if slot not in by_slot]
    if len(by_slot) + len(leaf_slots) != count - first:
        raise SystemExit('Fixture does not classify every legacy slot')
    renames = []
    for base in abi['names']:
        if base in abi['methods']:
            renames.append((abi['methods'][base], base))
        else:
            renames.append((int(base[len('opaque'):]), base))
    renames.sort()
    # Pinned GopFramebuffer 53f49cd overrides IOMobileFramebuffer::protectionBits (slot 367)
    # only when this macro is defined; without the override the class stays abstract.
    protection_define = '#define NATIVE_LEGACY_PROTECTION_BITS 1\n' if 'protectionBits' in abi['methods'] else ''
    header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opaque ABI storage for the original macOS 27 (26C5035r) IOMobileFramebufferLegacy,
// generated from {FIXTURE}. Every original slot is declared under a name whose
// pointer-authentication discriminator is the original slot's diversity, and every
// slot is pure here: the owned subclass answers all {count - first} legacy slots itself, so no
// original vtable entry or method symbol can be inherited or linked by accident.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={display['vsync_clients']};
static constexpr unsigned kRequestRect0={request['rect0']},kRequestRect1={request['rect1']},kRequestMasks={request['masks']},kRequestOptions={request['options']},kRequestDims={request['dims']},kRequestSurfaces={request['surfaces']};
static constexpr unsigned kLegacyCurrentSwap={display['current']};
static constexpr unsigned kRequestDropReasons={request.get('drop_reasons', 0)},kRequestSwapInfoA={request.get('swap_info_a', 0)},kRequestSwapInfoB={request.get('swap_info_b', 0)};
static constexpr unsigned kLegacySwapInfoTime={display.get('swap_info_time', 0)},kLegacySwapInfoHeld={display.get('swap_info_held', 0)};
static constexpr unsigned kNotifyAsyncReference={notify.get('async_reference', 0)},kNotifyMask={notify.get('mask', 0)},kNotifyLastTime={notify.get('last_time', 0)};
static constexpr unsigned kLegacyDefaultSurface={display['default_surface']};
#define NATIVE_LEGACY_MACOS 1
#define NATIVE_LEGACY_DYNAMIC_BINDING 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
#define NATIVE_LEGACY_DEFAULT_SURFACE 0
{protection_define}#define NATIVE_LEGACY_LEAVES(LEAF) {' '.join(f'LEAF({slot})' for slot in leaf_slots)}
extern "C" void native_baldur_gop_adopt(void *);
extern "C" void native_legacy_parent_free(void *);
extern "C" bool native_legacy_parent_start(void *,IOService *);
extern "C" void native_legacy_parent_stop(void *,IOService *);
extern "C" IOReturn native_legacy_parent_set_power_state(void *,unsigned long,IOService *);
extern "C" IOReturn native_legacy_parent_new_user_client(void *,task_t,void *,UInt32,IOUserClient **);
extern "C" bool native_legacy_parent_refresh_attributes(void *,uint64_t *,bool);
extern "C" void native_legacy_parent_complete_current_swap(void *);
extern "C" void native_legacy_parent_clear_swap_queue(void *);
extern "C" void native_legacy_parent_display_dimensions(void *,uint32_t *,uint32_t *);
extern "C" int native_legacy_parent_apply_state_request(void *,OriginalLegacyStateRequest *,bool);
extern "C" void native_legacy_parent_create_default_surface(void *);
extern "C" void native_legacy_power_transition(bool);
'''
    for slot, base in renames:
        header += f'#define {base} {abi["names"][base][0]}\n'
    header += f'''class IOMobileFramebufferLegacy : public IOService {{
protected:
 IOMobileFramebufferLegacy(const OSMetaClass *meta) : IOService(meta) {{}}
 ~IOMobileFramebufferLegacy() override = default;
public:
 unsigned char originalPrivate[{int(abi['instance_size'], 16)}-sizeof(IOService)];
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{display['width']},&width,4);memcpy(reinterpret_cast<unsigned char *>(this)+{display['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{display['head']},sizeof(request));return request;
 }}
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {{
  const OriginalLegacySwapRequest *next=nullptr;
  if(request)memcpy(&next,reinterpret_cast<const unsigned char *>(request)+{request['next']},sizeof(next));
  return next;
 }}
 // Tail queue: head {display['head']}, tail pointer {display['tail']}, each request's next {request['next']} and previous link {request['prev']};
 // macOS 27 urgent cursor swaps (req+0x6d4==1) use TAILQ_INSERT_HEAD, pushing an in-flight
 // swap behind head. Walk up to 64 hops, verify BSD TAILQ invariants, and unlink from any
 // position into current_swap ({display['current']}) so fast cursor drag never deadlocks.
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr;
  memcpy(&current,self+{display['current']},8);memcpy(&head,self+{display['head']},8);memcpy(&tail,self+{display['tail']},8);
  if(!request || current || !head)return false;
  const unsigned char *cursor=reinterpret_cast<const unsigned char *>(head);
  const void *expectedPrev=self+{display['head']};
  bool found=false;
  for(unsigned hops=0;cursor && hops<64u;++hops) {{
   const void *curPrev=nullptr,*curNext=nullptr;
   memcpy(&curPrev,cursor+{request['prev']},8);
   memcpy(&curNext,cursor+{request['next']},8);
   if(curPrev!=expectedPrev)return false;
   if(cursor==bytes) {{found=true;break;}}
   expectedPrev=cursor+{request['next']};
   cursor=reinterpret_cast<const unsigned char *>(curNext);
  }}
  if(!found)return false;
  const void *next=nullptr,*previous=nullptr;
  memcpy(&next,bytes+{request['next']},8);memcpy(&previous,bytes+{request['prev']},8);
  if(previous!=expectedPrev)return false;
  if(next) {{
   const void *nextPrev=nullptr;
   memcpy(&nextPrev,reinterpret_cast<const unsigned char *>(next)+{request['prev']},8);
   if(nextPrev!=bytes+{request['next']})return false;
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{request['prev']},&previous,8);
  }} else {{
   if(tail!=bytes+{request['next']})return false;
   memcpy(self+{display['tail']},&previous,8);
  }}
  memcpy(const_cast<void *>(previous),&next,8);
  const void *nullPtr=nullptr;
  memcpy(const_cast<unsigned char *>(bytes)+{request['next']},&nullPtr,8);
  memcpy(const_cast<unsigned char *>(bytes)+{request['prev']},&nullPtr,8);
  memcpy(self+{display['current']},&request,8);
  return true;
 }}
'''
    for slot in range(first, count):
        if slot in by_slot:
            prototype = prototypes[by_slot[slot]].replace('=0', '').strip()
            header += f' virtual {prototype}=0;\n'
        else:
            header += f' virtual __attribute__((noreturn)) void opaque{slot}()=0;\n'
    header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={int(abi["instance_size"], 16)},"Actual original instance extent");\n'
    path.write_text(header)


def transform_display(source):
    text = source.read_text()
    request_include = '#include "NativeLegacyRequest.h"\n'
    if text.count(request_include) != 1:
        raise SystemExit('NativeLegacyDisplay.cpp request include changed')
    text = text.replace(request_include,
                        request_include + '#include "GopDisplayLayout.h"\n', 1)
    macro = 'OSDefineMetaClassAndStructors(NativeLegacyDisplay,IOMobileFramebufferLegacy)'
    if text.count(macro) != 1:
        raise SystemExit('NativeLegacyDisplay.cpp metaclass macro changed')
    binding = '''// pl21: bind to the live macOS 27 IOMobileFramebufferLegacy metaclass that
// package/GopDisplayStart.cpp resolves by name; no original symbol, address or
// vtable is linked into this object.
NativeLegacyDisplay::MetaClass NativeLegacyDisplay::gMetaClass;
const OSMetaClass * const NativeLegacyDisplay::metaClass = &NativeLegacyDisplay::gMetaClass;
const OSMetaClass * const NativeLegacyDisplay::superClass = &IOService::gMetaClass;
NativeLegacyDisplay::NativeLegacyDisplay(const OSMetaClass *meta) : IOMobileFramebufferLegacy(meta) {}
NativeLegacyDisplay::~NativeLegacyDisplay() {}
const OSMetaClass *NativeLegacyDisplay::getMetaClass() const { return &gMetaClass; }
extern "C" const OSMetaClass *native_baldur_legacy_parent(void);
NativeLegacyDisplay::MetaClass::MetaClass()
    : OSMetaClass("NativeLegacyDisplay", native_baldur_legacy_parent(), sizeof(NativeLegacyDisplay)) {}
OSDefineBasicStructors(NativeLegacyDisplay, IOMobileFramebufferLegacy)
OSDefineOperatorMethods(NativeLegacyDisplay)'''
    text = text.replace(macro, binding, 1)

    allocate = 'IOService *native_legacy_display_allocate(void) {return new NativeLegacyDisplay;}'
    if text.count(allocate) != 1:
        raise SystemExit('NativeLegacyDisplay.cpp allocation entry changed')
    text = text.replace(
        allocate,
        'IOService *native_legacy_display_allocate(void) {NativeLegacyDisplay *display=new NativeLegacyDisplay;'
        'if(display)native_baldur_gop_adopt(display);return display;}', 1)

    # Qualified base calls are the only place the source names the original class;
    # route each to the live adopted slot instead of an unresolvable symbol.
    for pattern, replacement in (
            ('IOMobileFramebufferLegacy::free();', 'native_legacy_parent_free(this);'),
            ('IOMobileFramebufferLegacy::stop(provider);', 'native_legacy_parent_stop(this,provider);'),
            ('IOMobileFramebufferLegacy::start(provider)', 'native_legacy_parent_start(this,provider)'),
            ('IOMobileFramebufferLegacy::setPowerState(ordinal,device)',
             'native_legacy_parent_set_power_state(this,ordinal,device)'),
            ('IOMobileFramebufferLegacy::getRefreshAttributes(words,fixed)',
             'native_legacy_parent_refresh_attributes(this,words,fixed)'),
            ('IOMobileFramebufferLegacy::completeCurrentSwap();',
             'native_legacy_parent_complete_current_swap(this);'),
            ('IOMobileFramebufferLegacy::newUserClient(task,security,type,client)',
             'native_legacy_parent_new_user_client(this,task,security,type,client)')):
        if pattern not in text:
            raise SystemExit(f'NativeLegacyDisplay.cpp lost the original call: {pattern}')
        text = text.replace(pattern, replacement)

    anchor = '#define LEAF(n)'
    if text.count(anchor) != 1:
        raise SystemExit('NativeLegacyDisplay.cpp leaf anchor changed')
    forwarders = ('    // pl21: base bodies this backend does not implement dispatch through the adopted live vtable.\n'
                  '    void getDisplayDimensions(uint32_t *width,uint32_t *height) override {native_legacy_parent_display_dimensions(this,width,height);}\n'
                  '    void completeCurrentSwap() override {native_legacy_parent_complete_current_swap(this);}\n'
                  '    int applyStateRequest(OriginalLegacyStateRequest *request,bool powered) override {\n'
                  '        const int rc=native_legacy_parent_apply_state_request(this,request,powered);\n'
                  '        if(rc==0 && request && !request->skipPowered) {\n'
                  '            if(!request->powered)tbEnterPanelStandby();\n'
                  '            native_legacy_power_transition(request->powered!=0);\n'
                  '        }\n'
                  '        return rc;\n'
                  '    }\n'
                  '    void create_default_fb_surface() override {native_legacy_parent_create_default_surface(this);}\n')
    text = text.replace(anchor, forwarders + anchor, 1)

    # pl43: IOMobileFramebufferLegacy::start() only runs IOService::start(); the
    # platform subclass that normally supplies the panel is the sole caller of
    # startHardware(). Nothing called it here, so bootMapping and primary stayed
    # unset and the offline PM gate rejected every start. Call it explicitly, and
    # make every silent early exit of the backend visible on the CDC log.
    patches = (
        # pl45: pl44 proved the crash is inside this function - the log stops
        # after native_baldur_gop_display_start() announced "start" and shows no
        # byte from startDisplay() itself. Each of the four sub-steps now
        # announces itself, so the next hardware run names the exact step
        # instead of ending at the caller. IOLog is used because this generated
        # translation unit already calls it (IOKit/IOLib.h); it reaches COM5
        # through the same kprintf -> _cnputc -> CDC tap path as the existing
        # GopDisplay lines.
        ('    bool startDisplay(IOService *provider) {\n'
         '        if(!native_legacy_parent_start(this,provider))return false;\n',
         '    bool startDisplay(IOService *provider) {\n'
         '        IOLog("BALDUR GopDisplay: startDisplay 1/4 before base start\\n");\n'
         '        if(!native_legacy_parent_start(this,provider)){IOLog("BALDUR GopDisplay: startDisplay 1/4 base start failed\\n");IOLog("BALDUR GopDisplay: base start failed\\n");return false;}\n'
         '        IOLog("BALDUR GopDisplay: startDisplay 2/4 after base start\\n");\n'
         '        // No caller in this port reached startHardware(): the platform subclass that\n'
         '        // owns the panel does that in Apple\'s stack and is absent here. Without it\n'
         '        // bootMapping and primary stay unset and the gate below rejects the start.\n'
         '        // Guard on bootMapping: now that NativeLegacyDisplay owns the start slot,\n'
         '        // the base start runs our overrides, and a second call here would map the\n'
         '        // same range twice and reset a display the base had already brought up.\n'
         '        IOLog("BALDUR GopDisplay: startDisplay 3/4 before startHardware\\n");\n'
         '        if(!bootMapping && !startHardware()){IOLog("BALDUR GopDisplay: startHardware failed\\n");return false;}\n'
         '        IOLog("BALDUR GopDisplay: startDisplay 4/4 after startHardware\\n");\n'
         '        IOLog("BALDUR GopDisplay: startHardware ok boot=%p primary=%u\\n",(void*)bootMapping,primary?1u:0u);\n'),
        ('        PE_Video video={};IOService *provider=getProvider();\n'
         '        if(!provider || PE_current_console(&video) || !video.v_baseAddr ||\n'
         '           !video.v_width || !video.v_height || video.v_depth!=32 || video.v_rotate ||\n'
         '           video.v_width>16384 || video.v_height>16384 || video.v_rowBytes<video.v_width*4 ||\n'
         '           video.v_rowBytes>UINT64_MAX/video.v_height)return false;\n'
         '        IOMemoryMap *mapping=provider->mapDeviceMemoryWithIndex(0,kIOMapInhibitCache);\n'
         '        if(!mapping)return false;\n',
         '        PE_Video video={};IOService *provider=getProvider();\n'
         '        if(!provider){IOLog("BALDUR GopDisplay: startHardware without provider\\n");return false;}\n'
         '        const int consoleErr=PE_current_console(&video);\n'
         '        if(consoleErr || !video.v_baseAddr || !video.v_width || !video.v_height ||\n'
         '           video.v_depth!=32 || video.v_rotate || video.v_width>16384 || video.v_height>16384 ||\n'
         '           video.v_rowBytes<video.v_width*4 || video.v_rowBytes>UINT64_MAX/video.v_height) {\n'
         '            IOLog("BALDUR GopDisplay: startHardware no usable console err=%d phys=%llx %ux%u depth=%u stride=%u rotate=%u\\n",\n'
         '                consoleErr,(unsigned long long)video.v_baseAddr,(unsigned)video.v_width,(unsigned)video.v_height,\n'
         '                (unsigned)video.v_depth,(unsigned)video.v_rowBytes,(unsigned)video.v_rotate);\n'
         '            return false;\n'
         '        }\n'
         '        IOMemoryMap *mapping=provider->mapDeviceMemoryWithIndex(0,kIOMapWriteCombineCache);\n'
         '        if(!mapping) {\n'
         '            IOLog("BALDUR GopDisplay: startHardware %s has no device memory at index 0\\n",\n'
         '                provider->getMetaClass()?provider->getMetaClass()->getClassName():"?");\n'
         '            return false;\n'
         '        }\n'),
        ('                OSSafeReleaseNULL(bootMapping);bootMapping=mapping;mapping=nullptr;primary=video.v_display==1;\n',
         '                IOLog("BALDUR GopDisplay: framebuffer mapped %ux%u stride=%u phys=%llx primary=%u\\n",\n'
         '                    width,height,(unsigned)video.v_rowBytes,(unsigned long long)mapping->getPhysicalAddress(),video.v_display==1?1u:0u);\n'
         '                OSSafeReleaseNULL(bootMapping);bootMapping=mapping;mapping=nullptr;primary=video.v_display==1;\n'),
        ('        if(enabled!=1 || phase!=4 || !provider || !bootMapping || !primary) {\n'
         '            native_legacy_pm_observed(1,kIOReturnNotReady,0);native_legacy_parent_stop(this,provider);return false;\n',
         '        if(enabled!=1 || phase!=4 || !provider || !bootMapping || !primary) {\n'
         '            IOLog("BALDUR GopDisplay: pm gate enabled=%u phase=%u provider=%p boot=%p primary=%u\\n",\n'
         '                enabled,phase,(void*)provider,(void*)bootMapping,primary?1u:0u);\n'
         '            native_legacy_pm_observed(1,kIOReturnNotReady,0);native_legacy_parent_stop(this,provider);return false;\n'),
        ('        PE_parse_boot_argn("offline-legacy-gop",&enabled,sizeof(enabled));\n'
         '        if(enabled!=1)return false;\n',
         '        PE_parse_boot_argn("offline-legacy-gop",&enabled,sizeof(enabled));\n'
         '        if(enabled!=1){IOLog("BALDUR GopDisplay: startHardware offline-legacy-gop=%u\\n",enabled);return false;}\n'),
        ('        bool valid=mapping->getVirtualAddress() && mapping->getPhysicalAddress()==video.v_baseAddr &&\n'
         '                   mapping->getLength()==video.v_rowBytes*video.v_height;\n',
         '        const IOPhysicalAddress mappedPhys=mapping->getPhysicalAddress();\n'
         '        const IOByteCount mappedBytes=mapping->getLength();\n'
         '        bool valid=mapping->getVirtualAddress() && mappedPhys==video.v_baseAddr &&\n'
         '                   mappedBytes==video.v_rowBytes*video.v_height;\n'
         '        if(!valid)IOLog("BALDUR GopDisplay: mapping does not match console va=%p phys=%llx/%llx bytes=%llu/%llu\\n",\n'
         '            (void*)mapping->getVirtualAddress(),(unsigned long long)mappedPhys,(unsigned long long)video.v_baseAddr,\n'
         '            (unsigned long long)mappedBytes,(unsigned long long)((uint64_t)video.v_rowBytes*video.v_height));\n'),
        ('            valid=width==video.v_width && height==video.v_height;\n',
         '            valid=width==video.v_width && height==video.v_height;\n'
         '            if(!valid)IOLog("BALDUR GopDisplay: dimensions %ux%u do not match console %ux%u\\n",\n'
         '                (unsigned)width,(unsigned)height,(unsigned)video.v_width,(unsigned)video.v_height);\n'),
        # pl52: the six macOS IOMFB client entry points are the only way WindowServer gets
        # a mode onto this display. Each one now records its first call and answer, so a
        # pl53 boot names the exact call that was refused instead of only "no frames".
        ('extern "C" void native_legacy_frame_colors_observed(const uint32_t *colors,const uint64_t *counts,uint64_t other);\n',
         'extern "C" void native_legacy_frame_colors_observed(const uint32_t *colors,const uint64_t *counts,uint64_t other);\n'
         '// 1 setDigitalOutMode, 2 setDisplayDevice, 3 setGammaTable, 4 setColorRemapMode,\n'
         '// 5 getColorRemapMode, 6 swapSetColorMatrix; first call of each is logged once.\n'
         'extern "C" void native_legacy_mode_observed(unsigned,uint32_t,uint32_t,IOReturn);\n'),
        # pl52: IODisplay is OSDefineMetaClassAndAbstractStructors in 26C5035r
        # (__ZNK9IODisplay9MetaClass5allocEv = movz x0,#0; ret), so pl51's
        # allocClassWithName("IODisplay") could only answer null and the worker always
        # logged "not attached". IODisplayConnect is the concrete IOGraphics nub whose
        # metaclass alloc constructs a real instance; it derives from IODisplay, and no
        # Mac can allocate the bare base class either, so CoreDisplay must accept the
        # subclass. Each step is reported so a failure names itself.
        ('        OSObject *object=(loaded==kOSReturnSuccess || loaded==kOSKextReturnStartStopError)?OSMetaClass::allocClassWithName("IODisplay"):nullptr;\n'
         '        IOService *display=OSDynamicCast(IOService,object);\n'
         '        OSData *edid=OSDynamicCast(OSData,self->getProperty("NativeDisplayEDID"));\n'
         '        bool attached=false;\n'
         '        if(display && edid && display->init()) {\n',
         '        OSObject *object=(loaded==kOSReturnSuccess || loaded==kOSKextReturnStartStopError)?OSMetaClass::allocClassWithName("IODisplay"):nullptr;\n'
         '        const bool abstractBase=(object==nullptr);\n'
         '        if(!object && (loaded==kOSReturnSuccess || loaded==kOSKextReturnStartStopError))object=OSMetaClass::allocClassWithName("IODisplayConnect");\n'
         '        IOService *display=OSDynamicCast(IOService,object);\n'
         '        OSData *edid=OSDynamicCast(OSData,self->getProperty("NativeDisplayEDID"));\n'
         '        bool attached=false;bool inited=false;\n'
         '        if(display && edid && (inited=display->init())) {\n'),
        ('        IOLog("NativeLegacyDisplay: display object %s (kext %d)\\n",attached?"attached":"not attached",(int)loaded);\n',
         '        IOLog("NativeLegacyDisplay: display object %s (kext %d object %p display %p class %s abstract %d init %d attach %d edid %d)\\n",\n'
         '            attached?"attached":"not attached",(int)loaded,(void *)object,(void *)display,\n'
         '            display && display->getMetaClass()?display->getMetaClass()->getClassName():"none",\n'
         '            (int)abstractBase,(int)inited,(int)attached,(int)(edid!=nullptr));\n'),
        ('        IOReturn status=native_legacy_parent_set_power_state(this,ordinal,device);\n'
         '        if(status==kIOReturnSuccess) {\n'
         '            if(ordinal==0){__atomic_store_n(&native_legacy_panel_off,1u,__ATOMIC_RELEASE);if(&sheng_display_standby_notify)sheng_display_standby_notify(true);}\n'
         '            else if(ordinal==1 && !gPanelBlanked){__atomic_store_n(&native_legacy_panel_off,0u,__ATOMIC_RELEASE);if(&sheng_display_standby_notify)sheng_display_standby_notify(false);}\n'
         '        }\n'
         '        native_legacy_pm_observed(4,status,ordinal);return status;\n',
         '        IOReturn status=native_legacy_parent_set_power_state(this,ordinal,device);\n'
         '        if(status==kIOReturnSuccess) {\n'
         '            if(ordinal==0){__atomic_store_n(&native_legacy_panel_off,1u,__ATOMIC_RELEASE);}\n'
         '            else if(ordinal==1){gPanelBlanked=false;__atomic_store_n(&native_legacy_panel_off,0u,__ATOMIC_RELEASE);}\n'
         '            native_legacy_power_transition(ordinal!=0);\n'
         '        }\n'
         '        native_legacy_pm_observed(4,status,ordinal);return status;\n'),
        ('    IOReturn setDigitalOutMode(uint32_t colorID,uint32_t timingID) override {\n'
         '        if(colorID!=kDisplayColorID || timingID!=kDisplayTimingID)return kIOReturnBadArgument;\n'
         '        uint32_t width=0,height=0;getDisplayDimensions(&width,&height);\n'
         '        setProperty("DisplayWidth",width,32);setProperty("DisplayHeight",height,32);setProperty("DPTimingModeId",timingID,32);\n'
         '        return kIOReturnSuccess;\n'
         '    }\n',
         '    IOReturn setDigitalOutMode(uint32_t colorID,uint32_t timingID) override {\n'
         '        if(colorID!=kDisplayColorID || timingID!=kDisplayTimingID){native_legacy_mode_observed(1,colorID,timingID,kIOReturnBadArgument);return kIOReturnBadArgument;}\n'
         '        uint32_t width=0,height=0;getDisplayDimensions(&width,&height);\n'
         '        setProperty("DisplayWidth",width,32);setProperty("DisplayHeight",height,32);setProperty("DPTimingModeId",timingID,32);\n'
         '        native_legacy_mode_observed(1,colorID,timingID,kIOReturnSuccess);\n'
         '        return kIOReturnSuccess;\n'
         '    }\n'),
        ('    IOReturn setDisplayDevice(uint32_t) override {return kIOReturnSuccess;}\n',
         '    IOReturn setDisplayDevice(uint32_t device) override {native_legacy_mode_observed(2,device,0,kIOReturnSuccess);return kIOReturnSuccess;}\n'),
        ('    IOReturn setGammaTable(void *) override {return legacyHwColorEnabled()?kIOReturnSuccess:kIOReturnUnsupported;}\n',
         '    IOReturn setGammaTable(void *) override {IOReturn r=legacyHwColorEnabled()?kIOReturnSuccess:kIOReturnUnsupported;native_legacy_mode_observed(3,0,0,r);return r;}\n'),
        ('    IOReturn setColorRemapMode(uint32_t mode) override {colorRemapMode=mode;return kIOReturnSuccess;}\n',
         '    IOReturn setColorRemapMode(uint32_t mode) override {colorRemapMode=mode;native_legacy_mode_observed(4,mode,0,kIOReturnSuccess);return kIOReturnSuccess;}\n'),
        ('    IOReturn getColorRemapMode(uint32_t *mode) override {if(!mode)return kIOReturnBadArgument;*mode=colorRemapMode;return kIOReturnSuccess;}\n',
         '    IOReturn getColorRemapMode(uint32_t *mode) override {if(!mode){native_legacy_mode_observed(5,0,0,kIOReturnBadArgument);return kIOReturnBadArgument;}*mode=colorRemapMode;native_legacy_mode_observed(5,*mode,0,kIOReturnSuccess);return kIOReturnSuccess;}\n'),
        ('    IOReturn swapSetColorMatrix(void *,uint32_t,uint32_t) override {return legacyHwColorEnabled()?kIOReturnSuccess:kIOReturnUnsupported;}\n',
         '    IOReturn swapSetColorMatrix(void *,uint32_t,uint32_t) override {IOReturn r=legacyHwColorEnabled()?kIOReturnSuccess:kIOReturnUnsupported;native_legacy_mode_observed(6,0,0,r);return r;}\n'),
    )
    for before, after in patches:
        if text.count(before) != 1:
            raise SystemExit('NativeLegacyDisplay.cpp start patch anchor changed: ' + before.split('\n')[0])
        text = text.replace(before, after, 1)

    layout_patches = (
        ('extern "C" uint64_t native_legacy_surface_stride(OSObject *),native_legacy_surface_allocation(OSObject *);\n',
         'extern "C" uint64_t native_legacy_surface_stride(OSObject *),native_legacy_surface_allocation(OSObject *);\n'
         'extern "C" uint64_t native_legacy_surface_base_offset(OSObject *);\n'),
        ('        uint64_t sourceStride=native_legacy_surface_stride(surface);\n'
         '        uint64_t allocation=native_legacy_surface_allocation(surface);\n',
         '        uint64_t sourceStride=native_legacy_surface_stride(surface);\n'
         '        uint64_t sourceBaseOffset=native_legacy_surface_base_offset(surface);\n'
         '        uint64_t allocation=native_legacy_surface_allocation(surface);\n'),
        ('        if(!memory || !memory->metaCast("IOMemoryDescriptor") ||\n'
         '           !nativeScanoutFormat(format,planes) ||\n'
         '           !native_legacy_rect_in_bounds(srcRect,surfW,surfH) ||\n'
         '           !native_legacy_rect_in_bounds(dstRect,width,height) ||\n'
         '           !native_legacy_surface_bounds_bpp(srcRect[0]+srcRect[2],srcRect[1]+srcRect[3],bpp,sourceStride,allocation,memory->getLength()) ||\n',
         '        if(!memory || !memory->metaCast("IOMemoryDescriptor") ||\n'
         '           !nativeScanoutFormat(format,planes) ||\n'
         '           !native_legacy_rect_in_bounds(srcRect,surfW,surfH) ||\n'
         '           !native_legacy_rect_in_bounds(dstRect,width,height) ||\n'
         '           !native_legacy_surface_bounds_bpp(srcRect[0]+srcRect[2],srcRect[1]+srcRect[3],bpp,sourceStride,allocation,memory->getLength()) ||\n'
         '           !baldur_gop_plane_span(sourceBaseOffset,sourceStride,height,memory->getLength(),nullptr,nullptr) ||\n'),
        ('                if(descriptor && offset+8<=descriptor->getLength() && descriptor->readBytes(offset,pixel,8)==8) {\n',
         '                if(descriptor && sourceBaseOffset<=descriptor->getLength() && offset+8<=descriptor->getLength()-sourceBaseOffset &&\n'
         '                   descriptor->readBytes(sourceBaseOffset+offset,pixel,8)==8) {\n'),
        ('            if(slot>=0) {\n'
         '                if(phase1) {\n',
         '            uint32_t planeIova=0;\n'
         '            if(slot>=0 && baldur_gop_plane_iova(directSlots[slot].iova,sourceBaseOffset,memory->getLength(),&planeIova)) {\n'
         '                if(phase1) {\n'),
        ('                native_legacy_swap_stage(1);\n'
         '                if(&sheng_display_standby_wait_awake)sheng_display_standby_wait_awake();\n'
         '                flip(directSlots[slot].iova,uint32_t(sourceStride),&directSlots[slot]);directBoot=false;\n',
         '                native_legacy_swap_stage(1);\n'
         '                if(&sheng_display_standby_wait_awake)sheng_display_standby_wait_awake();\n'
         '                flip(planeIova,uint32_t(sourceStride),&directSlots[slot]);directBoot=false;\n'),
        ('        IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);\n'
         '        if(!source || !source->getVirtualAddress() || source->getLength()<allocation) {\n'
         '            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNoMemory,request,0);return;\n'
         '        }\n'
         '        flush_dcache64((addr64_t)source->getVirtualAddress(),(unsigned)source->getLength(),false);\n',
         '        IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);\n'
         '        if(!source || !source->getVirtualAddress() || source->getLength()<allocation) {\n'
         '            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNoMemory,request,0);return;\n'
         '        }\n'
         '        uint64_t sourceOffset=0,sourceBytes=0;\n'
         '        const uintptr_t sourceAddress=(uintptr_t)source->getVirtualAddress();\n'
         '        if(!baldur_gop_plane_span(sourceBaseOffset,sourceStride,height,source->getLength(),&sourceOffset,&sourceBytes) ||\n'
         '           sourceOffset>UINTPTR_MAX-sourceAddress) {\n'
         '            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;\n'
         '        }\n'
         '        const void *sourcePixels=(const void *)(sourceAddress+sourceOffset);\n'
         '        flush_dcache64((addr64_t)source->getVirtualAddress(),(unsigned)source->getLength(),false);\n'),
        ('                reinterpret_cast<const void *>(source->getVirtualAddress()),source->getLength(),sourceStride,width,height)) {\n',
         '                sourcePixels,sourceBytes,sourceStride,width,height)) {\n'),
        ('                    bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),\n'
         '                    source->getLength(),sourceStride,width,height,shadow,shadowValid);\n',
         '                    bootMapping->getLength(),video.v_rowBytes,sourcePixels,\n'
         '                    sourceBytes,sourceStride,width,height,shadow,shadowValid);\n'),
        ('                bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),\n'
         '                source->getLength(),sourceStride,width,height)) {\n',
         '                bootMapping->getLength(),video.v_rowBytes,sourcePixels,\n'
         '                sourceBytes,sourceStride,width,height)) {\n'),
        ('        const uint64_t outLen=args.bootMap->getLength();\n'
         '        const uint64_t rowBytes=uint64_t(args.width)*4;\n'
         '        for(uint32_t y=0;y<args.height && uint64_t(y+1)*args.dstRowBytes<=outLen;++y)\n'
         '            if(args.source->readBytes(uint64_t(y)*args.srcStride,out+uint64_t(y)*args.dstRowBytes,rowBytes)!=rowBytes)break;\n',
         '        const uint64_t outLen=args.bootMap->getLength();\n'
         '        const uint64_t rowBytes=uint64_t(args.width)*4;\n'
         '        for(uint32_t y=0;y<args.height && uint64_t(y+1)*args.dstRowBytes<=outLen;++y)\n'
         '            if(args.source->readBytes(uint64_t(y)*args.srcStride,out+uint64_t(y)*args.dstRowBytes,rowBytes)!=rowBytes)break;\n'),
        ('                       native_legacy_surface_bounds_bpp(srcRect[0]+srcRect[2],srcRect[1]+srcRect[3],bpp,\n'
         '                           native_legacy_surface_stride(surface),\n'
         '                           native_legacy_surface_allocation(surface),memory->getLength())) {\n',
         '                       native_legacy_surface_bounds_bpp(srcRect[0]+srcRect[2],srcRect[1]+srcRect[3],bpp,\n'
         '                           native_legacy_surface_stride(surface),\n'
         '                           native_legacy_surface_allocation(surface),memory->getLength()) &&\n'
         '                       baldur_gop_plane_span(native_legacy_surface_base_offset(surface),\n'
         '                           native_legacy_surface_stride(surface),height,memory->getLength(),nullptr,nullptr)) {\n'),
    )
    for before, after in layout_patches:
        if text.count(before) != 1:
            raise SystemExit('NativeLegacyDisplay.cpp plane-layout patch anchor changed: ' + before.split('\n')[0])
        text = text.replace(before, after, 1)

    sample_patches = (
        ('extern "C" void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes);\n',
         'extern "C" void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes);\n'
         'extern "C" uint64_t native_legacy_gop_sample_begin(uint32_t *,unsigned,const void *,uint64_t,uint64_t,\n'
         '    const volatile void *,uint64_t,uint64_t,uint32_t,uint32_t);\n'
         'extern "C" void native_legacy_gop_sample_end(uint64_t,uint64_t,const uint32_t *,const void *,uint64_t,uint64_t,uint32_t,\n'
         '    const volatile void *,uint64_t,uint32_t,uint32_t);\n'
         'extern "C" bool native_legacy_gop_frame_begin(const void *,uint64_t,uint64_t,\n'
         '    const volatile void *,uint64_t,uint64_t,uint32_t,uint32_t);\n'
         'extern "C" void native_legacy_gop_frame_abort(void);\n'
         'extern "C" void native_legacy_gop_frame_end(uint64_t,uint32_t,const volatile void *,uint64_t,uint32_t,uint32_t);\n'),
        ('        uint64_t copyStart;__asm__ volatile("isb\\n\\tmrs %0, cntpct_el0":"=r"(copyStart));\n'
         '        uint64_t stored=UINT64_MAX;\n',
         '        const volatile void *scanout=reinterpret_cast<const volatile void *>(bootMapping->getVirtualAddress());\n'
         '        uint32_t sampledSource[64];\n'
         '        const uint64_t sampleFrame=native_legacy_gop_sample_begin(sampledSource,64,sourcePixels,sourceBytes,\n'
         '            sourceStride,scanout,bootMapping->getLength(),video.v_rowBytes,width,height);\n'
         '        const uint64_t sampleTime=sampleFrame?nowUs():0;\n'
         '        const bool captureFrame=native_legacy_gop_frame_begin(sourcePixels,sourceBytes,sourceStride,\n'
         '            scanout,bootMapping->getLength(),video.v_rowBytes,width,height);\n'
         '        const uint64_t captureTime=captureFrame?nowUs():0;\n'
         '        uint64_t copyStart;__asm__ volatile("isb\\n\\tmrs %0, cntpct_el0":"=r"(copyStart));\n'
         '        uint64_t stored=UINT64_MAX;\n'),
        ('                sourceBytes,sourceStride,width,height)) {\n'
         '                OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;\n'
         '            }\n'
         '            stored=length;\n',
         '                sourceBytes,sourceStride,width,height)) {\n'
         '                if(captureFrame)native_legacy_gop_frame_abort();\n'
         '                OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;\n'
         '            }\n'
         '            stored=length;\n'),
        ('native_legacy_copy_timing_observed(copyEnd-copyStart,stored);}\n'
         '        OSSafeReleaseNULL(source);transferred=true;countFormat(8);obsPath(4);\n',
         'native_legacy_copy_timing_observed(copyEnd-copyStart,stored);}\n'
         '        if(sampleFrame)native_legacy_gop_sample_end(sampleFrame,sampleTime,sampledSource,sourcePixels,\n'
         '            sourceStride,sourceOffset,native_legacy_surface_format(surface),scanout,video.v_rowBytes,width,height);\n'
         '        if(captureFrame)native_legacy_gop_frame_end(captureTime,native_legacy_surface_format(surface),\n'
         '            scanout,video.v_rowBytes,width,height);\n'
         '        OSSafeReleaseNULL(source);transferred=true;countFormat(8);obsPath(4);\n'),
    )
    for before, after in sample_patches:
        if text.count(before) != 1:
            raise SystemExit('NativeLegacyDisplay.cpp pixel-observation patch anchor changed: ' + before.split('\n')[0])
        text = text.replace(before, after, 1)

    # pl126: the panel has no gamma hardware and the render server never calls
    # setGammaTable - the hardware log of a working boot shows only mode 5, 2 and
    # 6 ever asked for, so nothing between the compositor and the scanout encodes
    # a linear-light surface. A photograph of the lock screen measured 173 where
    # macOS shows 215, while full white stayed 255: the whole mid range is
    # collapsed, not the contrast. Encode sRGB in the CPU copy instead, and let
    # boot-arg fb-gamma select the variant so one kernel answers the question
    # twice: 0 or absent is the previous behaviour, 1 adds the table, 2 adds the
    # table and DefaultColorSpaceIsSRGB (which also asks the render server to
    # encode, and would double-encode if the table were on as well).
    srgb_rows = (
        (0, 13, 22, 28, 34, 38, 42, 46, 50, 53, 56, 59, 61, 64, 66, 69),
        (71, 73, 75, 77, 79, 81, 83, 85, 86, 88, 90, 92, 93, 95, 96, 98),
        (99, 101, 102, 104, 105, 106, 108, 109, 110, 112, 113, 114, 115, 117, 118, 119),
        (120, 121, 122, 124, 125, 126, 127, 128, 129, 130, 131, 132, 133, 134, 135, 136),
        (137, 138, 139, 140, 141, 142, 143, 144, 145, 146, 147, 148, 148, 149, 150, 151),
        (152, 153, 154, 155, 155, 156, 157, 158, 159, 159, 160, 161, 162, 163, 163, 164),
        (165, 166, 167, 167, 168, 169, 170, 170, 171, 172, 173, 173, 174, 175, 175, 176),
        (177, 178, 178, 179, 180, 180, 181, 182, 182, 183, 184, 185, 185, 186, 187, 187),
        (188, 189, 189, 190, 190, 191, 192, 192, 193, 194, 194, 195, 196, 196, 197, 197),
        (198, 199, 199, 200, 200, 201, 202, 202, 203, 203, 204, 205, 205, 206, 206, 207),
        (208, 208, 209, 209, 210, 210, 211, 212, 212, 213, 213, 214, 214, 215, 215, 216),
        (216, 217, 218, 218, 219, 219, 220, 220, 221, 221, 222, 222, 223, 223, 224, 224),
        (225, 226, 226, 227, 227, 228, 228, 229, 229, 230, 230, 231, 231, 232, 232, 233),
        (233, 234, 234, 235, 235, 236, 236, 237, 237, 238, 238, 238, 239, 239, 240, 240),
        (241, 241, 242, 242, 243, 243, 244, 244, 245, 245, 246, 246, 246, 247, 247, 248),
        (248, 249, 249, 250, 250, 251, 251, 251, 252, 252, 253, 253, 254, 254, 255, 255),
    )
    table = ''.join('    ' + ','.join(str(v) for v in row) + ',\n' for row in srgb_rows)
    srgb_helper = (
        '// pl126: sRGB encoding in the scanout copy (boot-arg fb-gamma, see below).\n'
        '// The 256 entries are the exact sRGB transfer function, rounded: v<=0.0031308\n'
        '// is v*12.92, everything else 1.055*v^(1/2.4)-0.055. The kernel has no pow(),\n'
        '// so the table is written out instead of computed.\n'
        'static const uint8_t native_legacy_srgb_table[256]={\n' + table + '};\n'
        '// 0 or absent: off, the previous behaviour. 1: encode the copy here. 2: leave the\n'
        '// copy alone and advertise DefaultColorSpaceIsSRGB instead, so the render server\n'
        '// encodes before it hands the surface over. The two are exclusive: asking for both\n'
        '// would encode twice, which is why one boot-arg selects one of the three.\n'
        'static inline unsigned native_legacy_gamma_mode(void) {\n'
        '    static unsigned mode=0xffffffffu;\n'
        '    if(mode==0xffffffffu){unsigned v=2u;PE_parse_boot_argn("fb-gamma",&v,sizeof v);mode=v;}\n'
        '    return mode;\n'
        '}\n'
        'static inline uint32_t native_legacy_srgb_pixel(uint32_t p) {\n'
        '    return (p&0xff000000u)|((uint32_t)native_legacy_srgb_table[(p>>16)&0xff]<<16)|\n'
        '        ((uint32_t)native_legacy_srgb_table[(p>>8)&0xff]<<8)|(uint32_t)native_legacy_srgb_table[p&0xff];\n'
        '}\n'
        '// Same layout and validation as native_legacy_copy_pixels; only the colour channels\n'
        '// go through the table. Alpha is copied through untouched, as the plain path does.\n'
        'static inline int native_legacy_copy_pixels_srgb(volatile void *destination,\n'
        '    uint64_t destinationBytes, uint64_t destinationStride, const void *source,\n'
        '    uint64_t sourceBytes, uint64_t sourceStride, uint32_t width, uint32_t height) {\n'
        '    if (!native_legacy_copy_layout(destination,destinationBytes,destinationStride,\n'
        '        source,sourceBytes,sourceStride,width,height)) return 0;\n'
        '    uintptr_t dst=(uintptr_t)destination, src=(uintptr_t)source;\n'
        '    int wide=!(dst&7) && !(destinationStride&7);\n'
        '    for (uint32_t row=0;row<height;++row) {\n'
        '        volatile uint32_t *out=(volatile uint32_t *)(dst+row*destinationStride);\n'
        '        const unsigned char *in=(const unsigned char *)(src+row*sourceStride);\n'
        '        uint32_t column=0;\n'
        '        if (wide) {\n'
        '            volatile uint64_t *out64=(volatile uint64_t *)out;\n'
        '            for (;column+2<=width;column+=2) {\n'
        '                uint32_t a,b;\n'
        '                __builtin_memcpy(&a,in+(uint64_t)column*4,4);__builtin_memcpy(&b,in+(uint64_t)column*4+4,4);\n'
        '                out64[column/2]=((uint64_t)native_legacy_srgb_pixel(b)<<32)|native_legacy_srgb_pixel(a);\n'
        '            }\n'
        '        }\n'
        '        for (;column<width;++column) {\n'
        '            uint32_t value;\n'
        '            __builtin_memcpy(&value,in+(uint64_t)column*4,4);\n'
        '            out[column]=native_legacy_srgb_pixel(value);\n'
        '        }\n'
        '    }\n'
        '    return 1;\n'
        '}\n'
        '// What the swap path calls: the plain move unless fb-gamma=1 asks for encoding here.\n'
        '// Mode 2 leaves the bytes alone because the render server is asked to encode instead.\n'
        'static inline int native_legacy_copy_scanout(volatile void *destination,uint64_t destinationBytes,\n'
        '    uint64_t destinationStride,const void *source,uint64_t sourceBytes,uint64_t sourceStride,\n'
        '    uint32_t width,uint32_t height) {\n'
        '    if (native_legacy_gamma_mode()!=1) return native_legacy_copy_pixels(destination,destinationBytes,\n'
        '        destinationStride,source,sourceBytes,sourceStride,width,height);\n'
        '    return native_legacy_copy_pixels_srgb(destination,destinationBytes,destinationStride,\n'
        '        source,sourceBytes,sourceStride,width,height);\n'
        '}\n')
    color_patches = (
        ('#include <kern/thread.h>\n#endif\n',
         '#include <kern/thread.h>\n#endif\n' + srgb_helper),
        ('!attributes->setObject("DefaultColorSpaceIsSRGB",kOSBooleanFalse) ||',
         '!attributes->setObject("DefaultColorSpaceIsSRGB",native_legacy_gamma_mode()>=2?kOSBooleanTrue:kOSBooleanFalse) ||'),
        ('edid[24]=0x02;', 'edid[24]=0x06;'),
        ('static inline bool nativeBgra(uint32_t format,uint32_t planes) {\n'
         '    return (format==0x42475241 && !planes) || (format==0x26424741 && planes<=1);\n'
         '}\n',
         'static inline bool nativeBgra(uint32_t format,uint32_t planes) {\n'
         '    return (format==0x42475241 || format==0x26424741) && planes<=1;\n'
         '}\n'),
        ('static inline bool nativeHalf(uint32_t format,uint32_t planes) {return format==0x52476841 && !planes;}\n',
         'static inline bool nativeHalf(uint32_t format,uint32_t planes) {\n'
         '    return (format==0x52476841 || format==0x26524768 || format==0x26524741) && planes<=1;\n'
         '}\n'),
        ('!putNumber(source,"IOMFBMaxCompressedSizeInBytes",0)',
         '!putNumber(source,"IOMFBMaxCompressedSizeInBytes",0) ||\n'
         '               !putNumber(source,"IOMFBCompressionSupport",0) ||\n'
         '               !putNumber(source,"IOMFBAsyncRGBCompressionSupport",0)'),
        ('setProperty("TimingElements",timings) && ',
         'setProperty("TimingElements",timings) && setProperty("PreferredTimingElements",timings) && '
         'setDigitalOutMode(kDisplayColorID,kDisplayTimingID)==kIOReturnSuccess && '),
        ('if(!native_legacy_copy_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),',
         'if(!native_legacy_copy_scanout(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),'),
        # The differential copy stores only the bytes that differ, straight from the source:
        # with the table on it would leave the first frame encoded and every later one raw.
        ('if(diffOff<0){unsigned v=0;PE_parse_boot_argn("fb-diff",&v,sizeof v);diffOff=(v!=1);}\n',
         'if(diffOff<0){unsigned v=0;PE_parse_boot_argn("fb-diff",&v,sizeof v);diffOff=(v!=1)||native_legacy_gamma_mode()==1;}\n'),
    )
    for before, after in color_patches:
        if text.count(before) != 1:
            raise SystemExit('NativeLegacyDisplay.cpp color patch anchor changed: ' + before.split('\n')[0])
        text = text.replace(before, after, 1)

    # Redirect direct scanout (dpu-scanout=1/2) away from upstream's hardcoded SM8550
    # 0x0ae01000 MDP window to SM8850P DPU v13.0 (BaldurDpu13.cpp) with fail-safe atomic
    # SMMU CB rollback and AW99706 swap-wake notification.
    direct_patches = (
        ('extern "C" void native_legacy_pm_observed(unsigned,IOReturn,unsigned long);\n',
         'extern "C" void native_legacy_pm_observed(unsigned,IOReturn,unsigned long);\n'
         'extern "C" bool baldur_dpu_direct_start(uint64_t panel_pa,uint32_t width,uint32_t height,uint32_t stride,uint32_t mode);\n'
         'extern "C" bool baldur_dpu_flip(uint32_t iova,uint32_t stride);\n'
         'extern "C" bool baldur_dpu_flush_pending(uint32_t *raw_flush);\n'
         'extern "C" bool baldur_dpu_faulted(void);\n'
         'extern "C" uint32_t baldur_dpu_vig0_addr(void);\n'
         'extern "C" uint32_t baldur_dpu_panel_iova(void);\n'
         'extern "C" uint32_t baldur_dpu_panel_epoch(void);\n'
         'extern "C" uint32_t baldur_dpu_panel_stride(void);\n'
         '#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX\n'
         'extern "C" bool baldur_touch_keyboard_visible(void);\n'
         'extern "C" uint32_t baldur_touch_keyboard_overlay(volatile void *dst,uint32_t stride);\n'
         '#else\n'
         'static inline bool baldur_touch_keyboard_visible(void) {return true;}\n'
         'extern "C" uint32_t baldur_touch_keyboard_overlay(volatile void *dst,uint32_t stride) __attribute__((weak_import));\n'
         '#endif\n'
         'extern "C" void baldur_backlight_note_frame(void);\n'),
        ('    IOMemoryMap *mdpMap=nullptr;\n    volatile uint32_t *mdp=nullptr;\n',
         ''),
        ('        if(!directBoot && mdp && directSlots[entry].iova && mdp[(kVig[0]+0x14)/4]==directSlots[entry].iova)',
         '        if(!directBoot && directSlots[entry].iova && baldur_dpu_vig0_addr()==directSlots[entry].iova)'),
        ('    static constexpr uint32_t kVig[2]={0x4000,0x6000},kCtlFlush=0x15018,kBootIova=0xb8000000U,kBootStride=0x2fa0;\n',
         ''),
        ('        if(mode<2 || !&native_ufs_dpu_map || !&native_ufs_dpu_state || !(native_ufs_dpu_state>>31) || !primary)return;\n'
         '        IODeviceMemory *memory=IODeviceMemory::withRange(0xae01000,0x8f000);\n'
         '        mdpMap=memory?memory->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;\n'
         '        if(memory)memory->release();\n',
         '        if(mode<1 || !primary)return;\n'
         '        PE_Video dv={};uint32_t dw=0,dh=0;getDisplayDimensions(&dw,&dh);\n'
         '        if(PE_current_console(&dv) || !baldur_dpu_direct_start(dv.v_baseAddr,dw,dh,uint32_t(dv.v_rowBytes),mode)) {\n'
         '            printf("BALDUR GopDisplay: SM8850 DPU13 direct start refused mode=%u\\n",mode);\n'
         '            return;\n'
         '        }\n'
         '        if(mode<2 || !&native_ufs_dpu_map || !&native_ufs_dpu_state || !(native_ufs_dpu_state>>31))return;\n'
         '        printf("BALDUR GopDisplay: SM8850 DPU13 direct armed mode=%u dpu_state=%08x\\n",mode,(unsigned)native_ufs_dpu_state);\n'),
        ('        if(!mdpMap || !directPages || !addedLatch) {\n',
         '        if(!directPages || !addedLatch) {\n'
         '            printf("BALDUR GopDisplay: direct setup failed pages=%d latch=%d\\n",directPages?1:0,addedLatch?1:0);\n'),
        ('            OSSafeReleaseNULL(mdpMap);',
         '            '),
        ('        mdp=reinterpret_cast<volatile uint32_t *>(mdpMap->getVirtualAddress());\n',
         ''),
        ('        directOn=true;\n'
         '        __atomic_store_n(&gDirectDisplay,this,__ATOMIC_RELEASE);\n',
         '        directOn=true;\n'
         '        __atomic_store_n(&gDirectDisplay,this,__ATOMIC_RELEASE);\n'
         '        printf("BALDUR GopDisplay: SM8850 DPU13 direct live pages=%p\\n",(void *)directPages);\n'),
        ('        for(uint32_t vig:kVig){mdp[(vig+0x14)/4]=iova;mdp[(vig+0x24)/4]=effStride&0xffff;}\n'
         '        __asm__ volatile("dsb sy" ::: "memory");\n'
         '        mdp[kCtlFlush/4]=0x3;\n'
         '        __asm__ volatile("dsb sy" ::: "memory");\n',
         '        if(!baldur_dpu_flip(iova,effStride)){directOn=false;directBoot=true;shownSlot=-1;}\n'),
        ('        const uint32_t flush=mdp[kCtlFlush/4];\n'
         '        bool pending=(flush&0x3)!=0;\n',
         '        uint32_t flush=0;\n'
         '        bool pending=baldur_dpu_flush_pending(&flush);\n'
         '        if(baldur_dpu_faulted()){directOn=false;directBoot=true;shownSlot=-1;}\n'),
        ('        flip(kBootIova,kBootStride);directBoot=true;shownSlot=-1;\n',
         '        flip(baldur_dpu_panel_iova(),baldur_dpu_panel_stride());directBoot=true;shownSlot=-1;\n'),
        ('        if(nativeFull && directOn && !half && !gpuBypass && !latchRequest) {\n',
         '        baldur_backlight_note_frame();\n'
         '        if(nativeFull && directOn && !half && !gpuBypass && !latchRequest) {\n'),
    )
    for before, after in direct_patches:
        if text.count(before) != 1:
            raise SystemExit('NativeLegacyDisplay.cpp direct patch anchor changed: ' + before.split('\n')[0])
        text = text.replace(before, after, 1)

    # Fix two CPU-scanout defects observed on BALDUR Stage 4B v4:
    # 1. WindowServer submits swaps as soon as its Metal command buffer is scheduled,
    #    before the GPU finishes rendering. Upstream only called gpuWrote() on the
    #    directOn (DPU scanout) path, so the cpu8 copy read half-drawn / black HUDs.
    #    Create fenceTimer unconditionally and wait on gpuWrote(request) before copying.
    # 2. Upstream mapped and unmapped 6,400 pages (25.6 MB) on every swap, causing
    #    per-frame 8-CPU TLB shootdowns and severe animation stutter. Cache up to 4
    #    read-only IOMemoryMap views (matching WindowServer's swapchain) and release
    #    them on LRU eviction, stop(), and free(). Narrow flush_dcache64 to the active
    #    plane bytes.
    perf_patches = (
        ('    IOTimerEventSource *fenceTimer=nullptr;\n',
         '    IOTimerEventSource *fenceTimer=nullptr;\n'
         '    struct TbSourceView {IOMemoryDescriptor *memory;IOMemoryMap *view;uint64_t used;};\n'
         '    static constexpr unsigned kTbSources=4;\n'
         '    TbSourceView tbSources[kTbSources]={};\n'
         '    uint64_t tbSourceClock=0;\n'
         '    static bool tbGopFenceWaitEnabled() {\n'
         '        static int cached=-1;\n'
         '        if(cached<0) {\n'
         '            unsigned gpuMetal=0,wait=1;\n'
         '            PE_parse_boot_argn("gpu-metal",&gpuMetal,sizeof(gpuMetal));\n'
         '            PE_parse_boot_argn("baldur-gop-fence-wait",&wait,sizeof(wait));\n'
         '            cached=(gpuMetal!=0 && wait!=0)?1:0;\n'
         '        }\n'
         '        return cached!=0;\n'
         '    }\n'
         '    void tbClearSources() {\n'
         '        for(unsigned i=0;i<kTbSources;++i) {\n'
         '            OSSafeReleaseNULL(tbSources[i].view);\n'
         '            OSSafeReleaseNULL(tbSources[i].memory);\n'
         '            tbSources[i].used=0;\n'
         '        }\n'
         '    }\n'
         '    IOMemoryMap *tbMapSource(IOMemoryDescriptor *memory) {\n'
         '        if(!memory)return nullptr;\n'
         '        ++tbSourceClock;\n'
         '        for(unsigned i=0;i<kTbSources;++i) {\n'
         '            if(tbSources[i].memory==memory && tbSources[i].view) {\n'
         '                tbSources[i].used=tbSourceClock;\n'
         '                return tbSources[i].view;\n'
         '            }\n'
         '        }\n'
         '        unsigned pick=0;\n'
         '        for(unsigned i=0;i<kTbSources;++i) {\n'
         '            if(!tbSources[i].view){pick=i;break;}\n'
         '            if(tbSources[i].used<tbSources[pick].used)pick=i;\n'
         '        }\n'
         '        IOMemoryMap *view=memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);\n'
         '        if(!view || !view->getVirtualAddress()){OSSafeReleaseNULL(view);return nullptr;}\n'
         '        OSSafeReleaseNULL(tbSources[pick].view);\n'
         '        OSSafeReleaseNULL(tbSources[pick].memory);\n'
         '        memory->retain();\n'
         '        tbSources[pick]={memory,view,tbSourceClock};\n'
         '        return view;\n'
         '    }\n'),
        ('            known=&native_adreno_fences_detail?native_adreno_fences_detail(&submitted,&retired,detail):\n'
         '                (&native_adreno_fences && native_adreno_fences(&submitted,&retired));\n',
         '            known=&native_adreno_fences_detail?native_adreno_fences_detail(&submitted,&retired,detail):\n'
         '                (&native_adreno_fences && native_adreno_fences(&submitted,&retired));\n'
         '            if(!known && detail[2]==0 && !fenceCaptured){fenceFor=nullptr;return true;}\n'),
        ('    void free() override {stopVsync();if(logicalPM){PMstop();logicalPM=false;}primary=false;OSSafeReleaseNULL(bootMapping);native_legacy_parent_free(this);}\n',
         '    void free() override {stopVsync();tbClearSources();if(logicalPM){PMstop();logicalPM=false;}primary=false;OSSafeReleaseNULL(bootMapping);native_legacy_parent_free(this);}\n'),
        ('    void stop(IOService *provider) override {\n'
         '        stopVsync();\n',
         '    void stop(IOService *provider) override {\n'
         '        stopVsync();tbClearSources();\n'),
        ('        startVsync();startDirect();return true;\n',
         '        startVsync();startDirect();\n'
         '        if(!fenceTimer) {\n'
         '            IOWorkLoop *loop=getWorkLoop();\n'
         '            IOTimerEventSource *timer=loop?IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::fenceFired):nullptr;\n'
         '            if(timer && loop->addEventSource(timer)==kIOReturnSuccess)fenceTimer=timer;\n'
         '            else OSSafeReleaseNULL(timer);\n'
         '        }\n'
         '        return true;\n'),
        ('        IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);\n'
         '        if(!source || !source->getVirtualAddress() || source->getLength()<allocation) {\n'
         '            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNoMemory,request,0);return;\n'
         '        }\n'
         '        uint64_t sourceOffset=0,sourceBytes=0;\n'
         '        const uintptr_t sourceAddress=(uintptr_t)source->getVirtualAddress();\n'
         '        if(!baldur_gop_plane_span(sourceBaseOffset,sourceStride,height,source->getLength(),&sourceOffset,&sourceBytes) ||\n'
         '           sourceOffset>UINTPTR_MAX-sourceAddress) {\n'
         '            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;\n'
         '        }\n'
         '        const void *sourcePixels=(const void *)(sourceAddress+sourceOffset);\n'
         '        flush_dcache64((addr64_t)source->getVirtualAddress(),(unsigned)source->getLength(),false);\n',
         '        if(fenceTimer && tbGopFenceWaitEnabled() && !gpuWrote(request)){transferred=true;return;}\n'
         '        IOMemoryMap *source=tbMapSource(memory);\n'
         '        if(!source || !source->getVirtualAddress() || source->getLength()<allocation) {\n'
         '            native_legacy_transfer_observed(kIOReturnNoMemory,request,0);return;\n'
         '        }\n'
         '        uint64_t sourceOffset=0,sourceBytes=0;\n'
         '        const uintptr_t sourceAddress=(uintptr_t)source->getVirtualAddress();\n'
         '        if(!baldur_gop_plane_span(sourceBaseOffset,sourceStride,height,source->getLength(),&sourceOffset,&sourceBytes) ||\n'
         '           sourceOffset>UINTPTR_MAX-sourceAddress) {\n'
         '            native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;\n'
         '        }\n'
         '        const void *sourcePixels=(const void *)(sourceAddress+sourceOffset);\n'
         '        flush_dcache64((addr64_t)sourcePixels,(unsigned)sourceBytes,false);\n'),
        ('        if(!nativeFull) {\n'
         '            if(!native_legacy_prepare_scanout()) {OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}\n'
         '            uint64_t copyStart;__asm__ volatile("isb\\n\\tmrs %0, cntpct_el0":"=r"(copyStart));\n'
         '            const int blitted=native_legacy_blit_scaled(\n'
         '                reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),\n'
         '                bootMapping->getLength(),video.v_rowBytes,width,height,\n'
         '                reinterpret_cast<const void *>(source->getVirtualAddress()),source->getLength(),sourceStride,\n'
         '                srcRect,dstRect,half?1:0,half?halfTable():nullptr,0xff000000U);\n'
         '            if(!blitted) {\n'
         '                OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;\n'
         '            }\n'
         '            __asm__ volatile("dsb sy" ::: "memory");\n'
         '            {uint64_t copyEnd;__asm__ volatile("isb\\n\\tmrs %0, cntpct_el0":"=r"(copyEnd));native_legacy_copy_timing_observed(copyEnd-copyStart,length);}\n'
         '            shadowValid=false;OSSafeReleaseNULL(source);transferred=true;countFormat(half?9:8);obsPath(half?5:4);\n',
         '        if(!nativeFull) {\n'
         '            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}\n'
         '            uint64_t copyStart;__asm__ volatile("isb\\n\\tmrs %0, cntpct_el0":"=r"(copyStart));\n'
         '            const int blitted=native_legacy_blit_scaled(\n'
         '                reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),\n'
         '                bootMapping->getLength(),video.v_rowBytes,width,height,\n'
         '                sourcePixels,sourceBytes,sourceStride,\n'
         '                srcRect,dstRect,half?1:0,half?halfTable():nullptr,0xff000000U);\n'
         '            if(!blitted) {\n'
         '                native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;\n'
         '            }\n'
         '            __asm__ volatile("dsb sy" ::: "memory");\n'
         '            {uint64_t copyEnd;__asm__ volatile("isb\\n\\tmrs %0, cntpct_el0":"=r"(copyEnd));native_legacy_copy_timing_observed(copyEnd-copyStart,length);}\n'
         '            shadowValid=false;transferred=true;countFormat(half?9:8);obsPath(half?5:4);\n'),
        ('        if(half) {\n'
         '            if(!native_legacy_prepare_scanout()) {OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}\n',
         '        if(half) {\n'
         '            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}\n'),
        ('            if(!convertHalfRows(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),bootMapping->getLength(),video.v_rowBytes,\n'
         '                sourcePixels,sourceBytes,sourceStride,width,height)) {\n'
         '                OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;\n'
         '            }\n',
         '            if(tbGopConsoleKeep()) {\n'
         '                static uint32_t diagHalf=0;\n'
         '                const uint32_t sn=++diagHalf;\n'
         '                if(sn<=5 || (sn%30)==0) printf("BALDUR GopDisplay: half-swap %u %ux%u fmt=0x%x\\n",sn,width,height,format);\n'
         '            } else if(!convertHalfRows(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),bootMapping->getLength(),video.v_rowBytes,\n'
         '                sourcePixels,sourceBytes,sourceStride,width,height)) {\n'
         '                native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;\n'
         '            }\n'),
        ('            shadowValid=false;OSSafeReleaseNULL(source);transferred=true;countFormat(9);\n',
         '            shadowValid=false;transferred=true;countFormat(9);\n'),
        ('    void handOffConsole() {\n'
         '        if(consoleReleased)return;\n'
         '        consoleReleased=true;\n'
         '        vc_progress_set(FALSE,0);\n'
         '        PE_initialize_console(nullptr,kPEDisableScreen);\n'
         '    }\n',
         '    static bool tbGopConsoleKeep() {\n'
         '        static int keep=-1;\n'
         '        if(keep<0) {\n'
         '            unsigned v=0;\n'
         '            PE_parse_boot_argn("baldur-gop-console",&v,sizeof(v));\n'
         '            keep=(v>=2)?1:0;\n'
         '        }\n'
         '        return keep!=0;\n'
         '    }\n'
         '    uint32_t tbOverlayKeyboard(uint32_t w,uint32_t h,uint64_t rowBytes) {\n'
         '#if !defined(XNU_TARGET_OS_OSX) || !XNU_TARGET_OS_OSX\n'
         '        if(!baldur_touch_keyboard_overlay)return 0;\n'
         '#endif\n'
         '        if(!primary || tbGopConsoleKeep() ||\n'
         '           w!=1904 || h!=3040 || rowBytes<w*4u || rowBytes>UINT32_MAX ||\n'
         '           !bootMapping || bootMapping->getLength()<rowBytes*h)return 0;\n'
         '        return baldur_touch_keyboard_overlay(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),\n'
         '                                      uint32_t(rowBytes));\n'
         '    }\n'
         '    void handOffConsole() {\n'
         '        if(consoleReleased)return;\n'
         '        consoleReleased=true;\n'
         '        vc_progress_set(FALSE,0);\n'
         '        if(!tbGopConsoleKeep())PE_initialize_console(nullptr,kPEDisableScreen);\n'
         '    }\n'),
        ('        if(!native_legacy_copy_layout(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),\n'
         '            bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),\n'
         '            source->getLength(),sourceStride,width,height)) {\n'
         '            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;\n'
         '        }\n'
         '        if(!native_legacy_prepare_scanout()) {\n'
         '            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;\n'
         '        }\n',
         '        if(tbGopConsoleKeep()) {\n'
         '            static uint32_t diagSwaps=0;\n'
         '            const uint32_t sn=++diagSwaps;\n'
         '            if(sn<=5 || sn==10 || sn==20 || (sn%30)==0) {\n'
         '                const uint8_t *base=reinterpret_cast<const uint8_t *>(sourcePixels);\n'
         '                uint32_t nonBlack=0,samples=0,center=0;\n'
         '                for(uint32_t y=0;y<height;y+=32) {\n'
         '                    const uint32_t *row=reinterpret_cast<const uint32_t *>(base+(uint64_t)y*sourceStride);\n'
         '                    for(uint32_t x=0;x<width;x+=32) {\n'
         '                        const uint32_t px=row[x];\n'
         '                        if(px & 0x00ffffffu)++nonBlack;\n'
         '                        ++samples;\n'
         '                    }\n'
         '                }\n'
         '                if(height && width)center=reinterpret_cast<const uint32_t *>(base+(uint64_t)(height/2)*sourceStride)[width/2];\n'
         '                printf("BALDUR GopDisplay: swap %u %ux%u fmt=0x%x nonblack=%u/%u center=0x%08x\\n",\n'
         '                       sn,width,height,format,nonBlack,samples,center);\n'
         '            }\n'
         '            transferred=true;countFormat(8);obsPath(4);\n'
         '            native_legacy_transfer_observed(kIOReturnSuccess,request,length);\n'
         '            finishTransfer(request,false,mach_absolute_time());\n'
         '            return;\n'
         '        }\n'
         '        if(!native_legacy_copy_layout(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),\n'
         '            bootMapping->getLength(),video.v_rowBytes,sourcePixels,\n'
         '            sourceBytes,sourceStride,width,height)) {\n'
         '            native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;\n'
         '        }\n'
         '        if(!native_legacy_prepare_scanout()) {\n'
         '            native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;\n'
         '        }\n'),
        ('                if(captureFrame)native_legacy_gop_frame_abort();\n'
         '                OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;\n',
         '                if(captureFrame)native_legacy_gop_frame_abort();\n'
         '                native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;\n'),
        ('        OSSafeReleaseNULL(source);transferred=true;countFormat(8);obsPath(4);\n',
         '        transferred=true;countFormat(8);obsPath(4);\n'),
    )
    for before, after in perf_patches:
        if text.count(before) != 1:
            raise SystemExit('NativeLegacyDisplay.cpp perf patch anchor changed: ' + before.split('\n')[0])
        text = text.replace(before, after, 1)

    # Mode 1 scans the boot mapping continuously. Include the overlay in the
    # existing store barrier on each successful scaled, half or BGRA copy.
    for anchor in ('const int blitted=native_legacy_blit_scaled(',
                   'else if(!convertHalfRows(', 'if(!native_legacy_copy_scanout('):
        start = text.index(anchor)
        end = text.index('native_legacy_copy_timing_observed(', start)
        barrier = text.index('__asm__ volatile("dsb sy"', start, end)
        indent = text[text.rfind('\n', start, barrier) + 1:barrier]
        if indent.strip():
            raise SystemExit('NativeLegacyDisplay.cpp unexpected scanout barrier after ' + anchor)
        text = text[:barrier] + 'tbOverlayKeyboard(width,height,video.v_rowBytes);\n' + indent + text[barrier:]
    return add_landscape_mode(text)


def add_landscape_mode(text):
    """Expose a rotated desktop while leaving the console and DSI scanout in panel coordinates."""
    # installBootDimensions supplies the original family slots, validateSwap,
    # the IOAV timing and the EDID published before attachDisplayObject runs.
    # All mapping checks, blank fills and DPU probes still use physical rows.
    setup = r'''            unsigned land=0;
            PE_parse_boot_argn("tb-land",&land,sizeof(land));
            unsigned diff=0;PE_parse_boot_argn("tb-diff",&diff,sizeof(diff));
            tbDiff=diff==1;
            tbLandscape=(land==1 || land==2 || land==3) && video.v_display==1 && video.v_width==BALDUR_GOP_PANEL_WIDTH &&
                video.v_height==BALDUR_GOP_PANEL_HEIGHT && video.v_rowBytes<=UINT32_MAX;
            tbFlipped=tbLandscape && land==3;
            const bool reduce=tbLandscape && land==2;
            if(tbHalfSize!=reduce)tbClearSources();
            tbHalfSize=reduce;
            const unsigned scale=tbHalfSize?2u:1u;
            const uint32_t logicalWidth=uint32_t(tbLandscape?video.v_height/scale:video.v_width);
            const uint32_t logicalHeight=uint32_t(tbLandscape?video.v_width/scale:video.v_height);
            installBootDimensions(logicalWidth,logicalHeight);
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            valid=width==logicalWidth && height==logicalHeight;
            if(tbLandscape)IOLog("BALDUR GopDisplay: landscape %ux%u -> GOP %ux%u stride=%u\n",
                width,height,(unsigned)video.v_width,(unsigned)video.v_height,(unsigned)video.v_rowBytes);
'''
    # Full-frame swaps go straight from the mapped plane to the panel. A
    # source rectangle can begin inside a larger surface. Only genuinely
    # scaled or letterboxed frames need the temporary logical BGRX image.
    present = r'''        if(tbLandscape) {
            if(!tbGopConsoleKeep()) {
                if(sourceStride>UINT32_MAX || video.v_rowBytes>UINT32_MAX) {
                    native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
                }
                if(gpuBypass && !native_legacy_prepare_scanout()) {
                    native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
                }
                uint64_t copyStart;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyStart));
                const uint8_t *table=half?halfTable():(native_legacy_gamma_mode()==1?native_legacy_srgb_table:nullptr);
                if(half && !table){native_legacy_transfer_observed(kIOReturnNoMemory,request,0);return;}
                const auto *pixels=static_cast<const uint8_t *>(sourcePixels);
                uint64_t bytes=sourceBytes;
                uint32_t stride=uint32_t(sourceStride);
                bool copyHalf=half;
                const bool directSource=srcRect[2]==width && srcRect[3]==height &&
                    native_legacy_is_full_rect(dstRect,width,height);
                if(directSource) {
                    const uint64_t offset=uint64_t(srcRect[1])*sourceStride+uint64_t(srcRect[0])*bpp;
                    if(offset>=bytes){native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;}
                    pixels+=offset;bytes-=offset;
                } else {
                    if(!tbScaled)tbScaled=static_cast<uint8_t *>(IOMallocData(tbScaledBytes()));
                    if(!tbScaled){native_legacy_transfer_observed(kIOReturnNoMemory,request,0);return;}
                    stride=width*4u;
                    if(!native_legacy_blit_scaled(tbScaled,tbScaledBytes(),stride,width,height,
                        sourcePixels,sourceBytes,sourceStride,srcRect,dstRect,half?1:0,half?table:nullptr,0xff000000U)) {
                        native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
                    }
                    pixels=tbScaled;bytes=tbScaledBytes();copyHalf=false;
                    if(half)table=nullptr; // scaled blit already converted the half floats
                }
                // The overlay always uses native panel pixels. Convert only
                // its visible boundary to the source image's coordinate space.
                const uint32_t top=tbOverlayKeyboard(BALDUR_GOP_PANEL_WIDTH,BALDUR_GOP_PANEL_HEIGHT,video.v_rowBytes);
                const uint32_t rows=top && top<BALDUR_GOP_PANEL_WIDTH ? top/(tbHalfSize?2u:1u) : height;
                if(tbDiff && !tbPrev) {
                    tbPrev=static_cast<uint8_t *>(IOMallocData(tbPrevBytes()));
                    if(!tbPrev)tbDiff=false;
                }
                uint64_t gap=0;
                absolutetime_to_nanoseconds(copyStart-tbPrevTime,&gap);
                const bool compare=tbPrev && tbPrevRows==rows && tbPrevHalf==copyHalf &&
                    tbPrevTable==table && gap<1000000000ull && tbPrevFrames<120;
                const bool logGeometry=tbInfo++%64u==0u || tbPrevRows!=rows || tbPrevHalf!=copyHalf;
                tbPrevRows=0;
                uint32_t changed=0;
                if(!baldur_copy_landscape(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                    bootMapping->getLength(),uint32_t(video.v_rowBytes),pixels,bytes,stride,copyHalf,table,
                    rows,tbPrev,tbPrevBytes(),compare,&changed,tbHalfSize,tbFlipped)) {
                    native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
                }
                tbPrevRows=rows;tbPrevHalf=copyHalf;tbPrevTable=table;tbPrevTime=copyStart;
                tbPrevFrames=compare?tbPrevFrames+1:1;
                __asm__ volatile("dsb sy" ::: "memory");
                uint64_t copyEnd;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyEnd));
                native_legacy_copy_timing_observed(copyEnd-copyStart,changed*1024ull);
                if(logGeometry)
                    IOLog("BALDUR GopDisplay: rotation half=%u halfSize=%u surf=%ux%u src=%u,%u+%ux%u dst=%u,%u+%ux%u "
                          "logical=%ux%u stride=%u scaled=%u copyHalf=%u rows=%u diff=%u\n",
                          unsigned(half),unsigned(tbHalfSize),unsigned(surfW),unsigned(surfH),
                          srcRect[0],srcRect[1],srcRect[2],srcRect[3],dstRect[0],dstRect[1],dstRect[2],dstRect[3],
                          width,height,unsigned(sourceStride),unsigned(!directSource),unsigned(copyHalf),rows,unsigned(tbPrev!=nullptr));
            }
            shadowValid=false;transferred=true;countFormat(half?9:8);obsPath(half?5:4);
            native_legacy_transfer_observed(kIOReturnSuccess,request,length);
            finishTransfer(request,false,mach_absolute_time());
            return;
        }
'''
    patches = (
        ('extern "C" void baldur_backlight_note_frame(void);\n',
         'extern "C" void baldur_backlight_note_frame(void);\n'
         'extern "C" void baldur_gop_rotation_done(void);\n'
         'extern "C" void baldur_gop_swap_timing(uint64_t,unsigned,bool,bool,bool,const BaldurPanelTimes *,const void *);\n'
         'extern "C" bool baldur_gop_hw_pace_active(unsigned);\n'
         'extern "C" bool baldur_copy_landscape(volatile void *,uint64_t,uint32_t,const void *,uint64_t,uint32_t,bool,const uint8_t *,uint32_t,uint8_t *,uint64_t,bool,uint32_t *,bool,bool);\n'),
        ('    void tbClearSources() {\n',
         '    bool tbLandscape=false,tbHalfSize=false,tbFlipped=false;\n'
         '    unsigned tbScaledBytes() const {return BALDUR_GOP_PANEL_WIDTH*BALDUR_GOP_PANEL_HEIGHT*(tbHalfSize?1u:4u);}\n'
         '    uint8_t *tbScaled=nullptr;\n'
         '    unsigned tbPrevBytes() const {return tbScaledBytes()*2u;}\n'
         '    uint8_t *tbPrev=nullptr;const uint8_t *tbPrevTable=nullptr;\n'
         '    uint64_t tbPrevTime=0;uint32_t tbPrevRows=0,tbPrevFrames=0,tbInfo=0;\n'
         '    bool tbPrevHalf=false,tbDiff=false;\n'
         '    void tbClearSources() {\n'
         '        if(tbPrev){IOFreeData(tbPrev,tbPrevBytes());tbPrev=nullptr;tbPrevRows=0;}\n'
         '        if(tbScaled){IOFreeData(tbScaled,tbScaledBytes());tbScaled=nullptr;}\n'),
        ('            installBootDimensions((uint32_t)video.v_width,(uint32_t)video.v_height);\n'
         '            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);\n'
         '            valid=width==video.v_width && height==video.v_height;\n', setup),
        ('        PE_Video dv={};uint32_t dw=0,dh=0;getDisplayDimensions(&dw,&dh);\n',
         '        PE_Video dv={};uint32_t dw=0,dh=0;getDisplayDimensions(&dw,&dh);\n'
         '        if(tbLandscape){mode=1;dw=BALDUR_GOP_PANEL_WIDTH;dh=BALDUR_GOP_PANEL_HEIGHT;}\n'),
        ('            uint32_t bw=0,bh=0;getDisplayDimensions(&bw,&bh);\n',
         '            uint32_t bw=0,bh=0;getDisplayDimensions(&bw,&bh);\n'
         '            if(tbLandscape){bw=BALDUR_GOP_PANEL_WIDTH;bh=BALDUR_GOP_PANEL_HEIGHT;}\n'),
        ('        uint64_t length=(uint64_t)width*height*4;\n',
         '        uint64_t length=(uint64_t)width*height*4;\n'
         '        const uint32_t panelWidth=tbLandscape?BALDUR_GOP_PANEL_WIDTH:width;\n'
         '        const uint32_t panelHeight=tbLandscape?BALDUR_GOP_PANEL_HEIGHT:height;\n'
         '        const uint32_t sourceRows=tbLandscape?srcRect[1]+srcRect[3]:height;\n'),
        ('           video.v_width!=width || video.v_height!=height || video.v_depth!=32 || video.v_rotate ||\n'
         '           !native_legacy_surface_bounds(width,height,video.v_rowBytes,',
         '           video.v_width!=panelWidth || video.v_height!=panelHeight || video.v_depth!=32 || video.v_rotate ||\n'
         '           !native_legacy_surface_bounds(panelWidth,panelHeight,video.v_rowBytes,'),
        ('baldur_gop_plane_span(sourceBaseOffset,sourceStride,height,memory->getLength(),nullptr,nullptr)',
         'baldur_gop_plane_span(sourceBaseOffset,sourceStride,sourceRows,memory->getLength(),nullptr,nullptr)'),
        ('baldur_gop_plane_span(sourceBaseOffset,sourceStride,height,source->getLength(),&sourceOffset,&sourceBytes)',
         'baldur_gop_plane_span(sourceBaseOffset,sourceStride,sourceRows,source->getLength(),&sourceOffset,&sourceBytes)'),
        ('native_legacy_surface_stride(surface),height,memory->getLength(),nullptr,nullptr)) {',
         'native_legacy_surface_stride(surface),tbLandscape?srcRect[1]+srcRect[3]:height,memory->getLength(),nullptr,nullptr)) {'),
        ('        if(!gpuBypass) {\n            if(!native_legacy_prepare_scanout())',
         '        if(!gpuBypass && (!tbLandscape || !tbGopConsoleKeep())) {\n            if(!native_legacy_prepare_scanout())'),
        ('if(nativeFull && !gpuBypass && native_legacy_gpu_offer(',
         'const bool tbCanRotate=tbLandscape && !tbHalfSize && primary && !half && !sourceBaseOffset &&\n'
         '            !tbGopConsoleKeep() && native_legacy_gamma_mode()!=1 && !baldur_touch_keyboard_visible();\n'
         '        if(tbCanRotate && nativeFull && !gpuBypass && native_legacy_gpu_offer('),
        ('shadowValid=false;gpuRequest=request;',
         'tbPrevRows=0;shadowValid=false;gpuRequest=request;'),
        ('unsigned early=1;PE_parse_boot_argn("early-retire"',
         'unsigned early=0;PE_parse_boot_argn("early-retire"'),
        # Distinguish the actual IRQ callback from the watchdog timer.
        ('            native_legacy_vsync_observed(1,vsyncHz);\n            vsyncNext=now+vsyncInterval;',
         '            native_legacy_vsync_observed(6,vsyncHz);\n            vsyncNext=now+vsyncInterval;'),
        # The compositor may never subscribe to VSync. Sample completed swaps
        # under the display gate, without changing the display object layout.
        ('        gpuRequest=nullptr;\n        if(gpuRetired) {',
         '        gpuRequest=nullptr;\n        if(!status)baldur_gop_rotation_done();\n        if(gpuRetired) {'),
        ('        stat(11);note(6,-1,request);\n        removeValidated(request);',
         '        stat(11);note(6,-1,request);\n        const uint64_t tbValidated=validatedMachAt(request);\n'
         '        removeValidated(request);'),
        ('        native_legacy_retirement_observed(this);\n',
         '        native_legacy_retirement_observed(this);\n'
         '        if(primary)baldur_gop_swap_timing(tbValidated,vsyncHz,vsyncWanted(),vsyncArmed,gopHwVblank,times,this);\n'),
        ('        flush_dcache64((addr64_t)sourcePixels,(unsigned)sourceBytes,false);\n',
         '        flush_dcache64((addr64_t)sourcePixels,(unsigned)sourceBytes,false);\n' + present),
    )
    for before, after in patches:
        if text.count(before) != 1:
            raise SystemExit('NativeLegacyDisplay.cpp landscape patch anchor changed: ' + before.split('\n')[0])
        text = text.replace(before, after, 1)
    # Use the board's split-panel DMA layer only after the firmware pipe census.
    # Never advertise a detached layer unless both independent WC slots exist.
    def board_hook(before, after):
        nonlocal text
        if text.count(before) != 1:
            raise SystemExit('Baldur display hook anchor changed: ' + before[:86])
        text = text.replace(before, after, 1)

    board_hook('#include "GopDisplayLayout.h"\n',
               '#include "GopDisplayLayout.h"\n#include <IOKit/IOBufferMemoryDescriptor.h>\n#include <IOKit/IOInterruptEventSource.h>\n#include <kern/task.h>\n'
               '#include "../BaldurDpuDisplay/BaldurDpuDisplay.h"\n'
               '#include "../BaldurDpuDisplay/BaldurDpuProto.h"\nextern "C" unsigned baldur_overlay_take_test(void);\nextern "C" void baldur_pacing_set_irq(bool);\n'
               'extern "C" int baldur_a840_frame_fence(const uint32_t *, unsigned, uint32_t *, uint32_t *, uint32_t *) __attribute__((weak_import));\n')
    board_hook('void sheng_display_standby_wait_awake(void)', 'bool sheng_display_standby_wait_awake(void)')
    board_hook('        publishOneLayer();\n', '')
    a = text.index('        return true;\n    }\n    // CoreAnimation reads how many layers')
    b = text.index('    bool startDisplay(IOService *provider)', a)
    text = text[:a] + '        tbPlaneStart();\n        return true;\n    }\n#include "BaldurOverlay.inc"\n' + text[b:]
    # An untouched slot can hold an old ID, even for a rejected request.
    # Check the update mask before tracing or validating the primary.
    board_hook('            if(request)memcpy(&surface,reinterpret_cast<const unsigned char *>(request)+kRequestSurfaces,sizeof(surface));',
               '            if(request && (tbPlaneWord(request,kRequestMasks)&1u))'
               'memcpy(&surface,reinterpret_cast<const unsigned char *>(request)+kRequestSurfaces,sizeof(surface));')
    # A detached update must pass through tbPlaneKick in queue order.
    # Direct lookahead only understands complete primary frames.
    board_hook('        if(!next || !isValidated(next))return;\n',
               '        if(!next || !isValidated(next))return;\n'
               '        const uint32_t updated=tbPlaneWord(next,kRequestMasks);\n'
               '        if(!(updated&1u) || ((updated&0xeu) && tbPlane().owner==this))return;\n')
    board_hook('        if(presentNotDue(request))return;\n',
               '        if(presentNotDue(request) || tbPlaneKick(request))return;\n')
    board_hook('if(early==1 && retireSwap(request,true,0))', 'if(early==1 && !tbPlane().pending && retireSwap(request,true,0))')
    board_hook('        if(!retireSwap(request,force,confirmedTime)) {',
               '        const bool cursorCommit=(tbPlane().cursor || tbPlane().multiLayer) && tbPlane().pending==request;\n'
               '        tbPlaneCommit(request);\n'
               '        if(cursorCommit && tbPlane().enabled)confirmedTime=mach_absolute_time();\n'
               '        if(!retireSwap(request,force,confirmedTime)) {')
    board_hook('            d->clearStaged();', '            d->tbPlaneStop();\n            d->clearStaged();')
    board_hook('stopVsync();tbClearSources();if(logicalPM)', 'stopVsync();tbPlaneStop();tbClearSources();if(logicalPM)')
    board_hook('    bool cancelSwapsAfterTimeout() override {\n',
               '    bool cancelSwapsAfterTimeout() override {\n        tbPlaneDrop();\n')
    board_hook('            native_legacy_power_transition(ordinal!=0);\n',
               '            if(ordinal==0)tbEnterPanelStandby();\n'
               '            native_legacy_power_transition(ordinal!=0);\n')
    # Upgrade validated[] from 8 unlocked slots (which evict validated[0] and
    # deadlock no_head when WindowServer render + urgent cursor threads race
    # outside IOCommandGate) to 64 lock-free CAS slots with >10s zombie reclaim.
    board_hook(
        '    const OriginalLegacySwapRequest *validated[8]={};\n'
        '    bool isValidated(const OriginalLegacySwapRequest *request) const {\n'
        '        if(!request)return false;\n'
        '        for(auto entry: validated)if(entry==request)return true;\n'
        '        return false;\n'
        '    }\n'
        '    void removeValidated(const OriginalLegacySwapRequest *request) {for(unsigned i=0;i<8;++i)if(validated[i]==request){validated[i]=nullptr;validatedAt[i]=0;validatedAtMach[i]=0;traceRequestIds[i]=0;}}\n'
        '    uint64_t traceRequestIds[8];\n'
        '    uint64_t traceNextRequest=0;\n'
        '    uint64_t traceId(const OriginalLegacySwapRequest *r) {for(unsigned i=0;i<8;++i)if(validated[i]==r){if(!traceRequestIds[i])traceRequestIds[i]=++traceNextRequest;return traceRequestIds[i];}return 0;}\n'
        '    uint64_t validatedAt[8];   // no initializer: IOKit objects are allocated zeroed, and a member memset would push the constructor\'s call to the original C2 out of the binding check\'s window\n'
        '    uint64_t validatedAtMach[8];   // no initializer: mach_absolute_time() when request was validated\n'
        '    uint64_t validatedMachAt(const OriginalLegacySwapRequest *request) const {\n'
        '        for(unsigned i=0;i<8;++i)if(validated[i]==request)return validatedAtMach[i];\n'
        '        return 0;\n'
        '    }\n'
        '    static uint64_t nowUs() {uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000;}\n'
        '    unsigned validatedCount() const {unsigned n=0;for(auto entry: validated)if(entry)++n;return n;}\n'
        '    void stat(unsigned index) {native_legacy_swapstat[index]=native_legacy_swapstat[index]+1;}',
        '    static constexpr unsigned kValidatedCap=64u;\n'
        '    static const OriginalLegacySwapRequest *kValidatedBusy() {return reinterpret_cast<const OriginalLegacySwapRequest *>(uintptr_t(1u));}\n'
        '    const OriginalLegacySwapRequest *validated[kValidatedCap];   // no initializer: IOKit zero-inits; keeps C2 constructor <0x60 B\n'
        '    bool isValidated(const OriginalLegacySwapRequest *request) const {\n'
        '        if(!request || request==kValidatedBusy())return false;\n'
        '        for(unsigned i=0;i<kValidatedCap;++i)if(__atomic_load_n(&validated[i],__ATOMIC_ACQUIRE)==request)return true;\n'
        '        return false;\n'
        '    }\n'
        '    void removeValidated(const OriginalLegacySwapRequest *request) {\n'
        '        if(!request || request==kValidatedBusy())return;\n'
        '        for(unsigned i=0;i<kValidatedCap;++i) {\n'
        '            const OriginalLegacySwapRequest *exp=request;\n'
        '            if(__atomic_compare_exchange_n(&validated[i],&exp,kValidatedBusy(),false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) {\n'
        '                __atomic_store_n(&validatedAt[i],0ULL,__ATOMIC_RELAXED);\n'
        '                __atomic_store_n(&validatedAtMach[i],0ULL,__ATOMIC_RELAXED);\n'
        '                __atomic_store_n(&traceRequestIds[i],0ULL,__ATOMIC_RELAXED);\n'
        '                __atomic_store_n(&validated[i],nullptr,__ATOMIC_RELEASE);\n'
        '            }\n'
        '        }\n'
        '    }\n'
        '    uint64_t traceRequestIds[kValidatedCap];\n'
        '    uint64_t traceNextRequest=0;\n'
        '    uint64_t traceId(const OriginalLegacySwapRequest *r) {\n'
        '        if(!r || r==kValidatedBusy())return 0;\n'
        '        for(unsigned i=0;i<kValidatedCap;++i)if(__atomic_load_n(&validated[i],__ATOMIC_ACQUIRE)==r){\n'
        '            uint64_t id=__atomic_load_n(&traceRequestIds[i],__ATOMIC_RELAXED);\n'
        '            if(!id){id=__atomic_add_fetch(&traceNextRequest,1ULL,__ATOMIC_RELAXED);__atomic_store_n(&traceRequestIds[i],id,__ATOMIC_RELAXED);}\n'
        '            return id;\n'
        '        }\n'
        '        return 0;\n'
        '    }\n'
        '    uint64_t validatedAt[kValidatedCap];\n'
        '    uint64_t validatedAtMach[kValidatedCap];\n'
        '    uint64_t validatedMachAt(const OriginalLegacySwapRequest *request) const {\n'
        '        if(!request || request==kValidatedBusy())return 0;\n'
        '        for(unsigned i=0;i<kValidatedCap;++i)if(__atomic_load_n(&validated[i],__ATOMIC_ACQUIRE)==request)return __atomic_load_n(&validatedAtMach[i],__ATOMIC_RELAXED);\n'
        '        return 0;\n'
        '    }\n'
        '    static uint64_t nowUs() {uint64_t ns=0;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000;}\n'
        '    unsigned validatedCount() const {\n'
        '        unsigned n=0;\n'
        '        for(unsigned i=0;i<kValidatedCap;++i){const auto *e=__atomic_load_n(&validated[i],__ATOMIC_ACQUIRE);if(e && e!=kValidatedBusy())++n;}\n'
        '        return n;\n'
        '    }\n'
        '    void stat(unsigned index) {__atomic_fetch_add(&native_legacy_swapstat[index],1U,__ATOMIC_RELAXED);}')
    board_hook(
        '    uint64_t sinceValidated(const OriginalLegacySwapRequest *request) const {\n'
        '        for(unsigned i=0;i<8;++i)if(validated[i]==request && validatedAt[i])return nowUs()-validatedAt[i];\n'
        '        return 0;\n'
        '    }',
        '    uint64_t sinceValidated(const OriginalLegacySwapRequest *request) const {\n'
        '        if(!request || request==kValidatedBusy())return 0;\n'
        '        for(unsigned i=0;i<kValidatedCap;++i)if(__atomic_load_n(&validated[i],__ATOMIC_ACQUIRE)==request){\n'
        '            const uint64_t at=__atomic_load_n(&validatedAt[i],__ATOMIC_RELAXED);\n'
        '            return at?nowUs()-at:0;\n'
        '        }\n'
        '        return 0;\n'
        '    }')
    board_hook(
        '    void addValidated(const OriginalLegacySwapRequest *request) {\n'
        '        if(isValidated(request))return;\n'
        '        const uint64_t us=nowUs(),mt=mach_absolute_time();\n'
        '        for(unsigned i=0;i<8;++i)if(!validated[i]){validated[i]=request;validatedAt[i]=us;validatedAtMach[i]=mt;return;}\n'
        '        validated[0]=request;validatedAt[0]=us;validatedAtMach[0]=mt;\n'
        '    }',
        '    bool addValidated(const OriginalLegacySwapRequest *request) {\n'
        '        if(!request || request==kValidatedBusy())return false;\n'
        '        if(isValidated(request))return true;\n'
        '        const uint64_t us=nowUs(),mt=mach_absolute_time();\n'
        '        for(unsigned i=0;i<kValidatedCap;++i) {\n'
        '            const OriginalLegacySwapRequest *exp=nullptr;\n'
        '            if(__atomic_compare_exchange_n(&validated[i],&exp,kValidatedBusy(),false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) {\n'
        '                __atomic_store_n(&validatedAt[i],us,__ATOMIC_RELAXED);\n'
        '                __atomic_store_n(&validatedAtMach[i],mt,__ATOMIC_RELAXED);\n'
        '                __atomic_store_n(&traceRequestIds[i],0ULL,__ATOMIC_RELAXED);\n'
        '                __atomic_store_n(&validated[i],request,__ATOMIC_RELEASE);\n'
        '                return true;\n'
        '            }\n'
        '        }\n'
        '        return false;\n'
        '    }')
    board_hook(
        '        for(unsigned i=0;i<8;++i){validated[i]=nullptr;validatedAt[i]=0;validatedAtMach[i]=0;traceRequestIds[i]=0;}',
        '        for(unsigned i=0;i<kValidatedCap;++i){__atomic_store_n(&validatedAt[i],0ULL,__ATOMIC_RELAXED);__atomic_store_n(&validatedAtMach[i],0ULL,__ATOMIC_RELAXED);__atomic_store_n(&traceRequestIds[i],0ULL,__ATOMIC_RELAXED);__atomic_store_n(&validated[i],nullptr,__ATOMIC_RELEASE);}')
    board_hook(
        '            addValidated(request);stat(0);note(1,-1,request);const unsigned depth=validatedCount();if(depth>native_legacy_swapstat[15])native_legacy_swapstat[15]=depth;}',
        '            if(!addValidated(request)){accepted=false;reason=6;}\n'
        '            else{stat(0);note(1,-1,request);const unsigned depth=validatedCount();if(depth>native_legacy_swapstat[15])native_legacy_swapstat[15]=depth;}}')
    board_hook('            if(surface && surface->metaCast("IOSurface") && !surfaces[1] && !surfaces[2] && !surfaces[3] &&\n'
               '               native_legacy_single_layer_state(word(kRequestMasks),word(kRequestMasks+4),word(kRequestMasks+8))) {',
               '            if(!(word(kRequestMasks)&1u))surface=nullptr;\n'
               '            const bool pair=tbPlaneValidate(request,surfaces);\n'
               '            if((tbPlane().cursor || tbPlane().multiLayer) && (tbPlaneOnlyExtra(word(kRequestMasks)) || tbPlaneBgOnly(word(kRequestMasks),word(kRequestMasks+4),word(kRequestMasks+8)))) {\n'
               '                surface=nullptr;reason=6;accepted=pair;\n'
               '            } else if(pair && !surface && !(word(kRequestMasks)&1u) && (word(kRequestMasks)&0xeu)) {\n'
               '                reason=6;accepted=true;\n'
               '            } else if(surface && surface->metaCast("IOSurface") && (pair || (!surfaces[1] && !surfaces[2] && !surfaces[3] &&\n'
               '               native_legacy_single_layer_state(word(kRequestMasks),word(kRequestMasks+4),word(kRequestMasks+8))))) {')
    board_hook('               word(kRequestDims)==width && word(kRequestDims+4)==height && native_legacy_blank_state(word(kRequestMasks),word(kRequestMasks+4),word(kRequestMasks+8))) {',
               '               word(kRequestDims)==width && word(kRequestDims+4)==height && (word(kRequestMasks)&1u) && native_legacy_blank_state(word(kRequestMasks),word(kRequestMasks+4),word(kRequestMasks+8))) {')
    board_hook('                   native_legacy_rect_in_bounds(dstRect,width,height) &&\n',
               '                   native_legacy_rect_in_bounds(dstRect,width,height) &&\n'
               '                   !(tbPlane().multiLayer && tbPlane().advertised && !native_legacy_is_full_rect(dstRect,width,height)) &&\n')
    board_hook('            if(&sheng_display_standby_notify)sheng_display_standby_notify(true);',
               '            if(gPanelBlanked && !pendingSwapRequest() && &sheng_display_standby_notify)sheng_display_standby_notify(true);')
    add_dp_mirror(board_hook)
    add_panel_timing(board_hook)
    add_hw_pace(board_hook)
    add_panel_edid(board_hook)
    add_external_display(board_hook)
    add_primary_async_and_vbl(board_hook)
    add_panel_modes(board_hook)
    return text


def add_panel_edid(hook):
    """Keep the regular 165 scheduling profile intact. Only the explicit
    macOS 120 Hz comparison profile has a matching dual-INTF measurement.
    The base DTD and Type VII strategy follows UniXNU-caihong fef30ed5
    (scripts/build_pad_display.py, BSD-2-Clause-Patent) and UniXNU-iceland
    ed9dc17c (package/dp/NativeLegacyDisplay.cpp). Keep our IOAV polarity.
    """
    hook('uint64_t clock=(uint64_t)(width+hBlank)*(height+vBlank)*hz/10000;if(clock>0xffff)clock=0xffff;',
         r'''const uint64_t pixels=uint64_t(width+hBlank)*(height+vBlank);
        const bool panel120=hz==120 && ((width==3040 && height==1904) ||
                                        (width==1904 && height==3040));
        // Compatibility DTD only. The panel still publishes one IOAV timing.
        uint64_t clock=pixels*(panel120 ? 60 : hz)/10000;
        if(clock>0xffff)clock=0xffff;''')
    hook('d[17]=0x1a;                            // digital separate sync, h- v+ (CVT reduced blanking)',
         'd[17]=0x1a;                            // digital separate sync, H+ V- (same as IOAV)')
    container = ('x[0]=0x70;x[1]=0x20;x[2]=19;x[3]=0;x[4]=0;   // DisplayID 2.0 section: 19 bytes of data blocks\n'
                 '        x[5]=0x29;x[6]=0;x[7]=16;containerID(x+8);\n        ')
    hook(container + 'unsigned sum=0;for(unsigned i=1;i<24;++i)sum+=x[i];x[24]=(uint8_t)(0x100-(sum&0xff));',
         container + r'''if(panel120) {
            // Preserve the container ID at x+8, also used by the digitizer.
            uint8_t *block=x+5+x[2];
            block[0]=0x22; block[1]=0; block[2]=20;
            uint8_t *t=block+3;
            const uint32_t kHzMinusOne=uint32_t((pixels*hz+500)/1000)-1;
            for(unsigned i=0;i<3;++i)t[i]=uint8_t(kHzMinusOne>>(8*i));
            t[3]=0x88; // Rev 0 preferred timing, no exact standard aspect ratio.
            auto axis=[](uint8_t *out,unsigned active,unsigned blank,unsigned front,
                         unsigned sync,bool positive) {
                const unsigned values[]={active-1,blank-1,(front-1)|(positive?0x8000U:0U),sync-1};
                for(unsigned i=0;i<4;++i) {
                    out[2*i]=uint8_t(values[i]);
                    out[2*i+1]=uint8_t(values[i]>>8);
                }
            };
            axis(t+4,width,hBlank,hFront,hSync,d[17]&2U);
            axis(t+12,height,vBlank,vFront,vSync,d[17]&4U);
            x[2]+=23;
        }
        const unsigned end=5+x[2];
        uint8_t check=0;
        for(unsigned i=1;i<end;++i)check-=x[i];
        x[end]=check;''')


def add_panel_timing(hook):
    # Track the last kick that actually handed this primary frame to the GPU.
    # A callback can synchronously dispatch the next request. Detach the
    # completed sample on the stack before invoking any family notifications.
    hook('    void kickOnce() {', '''    static BaldurPanelTimes &tbPendingTimes() {
        static BaldurPanelTimes sample={};
        return sample;
    }
    void kickOnce() {''')
    hook('        if(presentNotDue(request) || tbPlaneKick(request))return;',
         '''        const uint64_t tbHead=mach_absolute_time();
        if(presentNotDue(request) || tbPlaneKick(request))return;''')
    hook('        if(!gpuBypass && (!tbLandscape || !tbGopConsoleKeep())) {',
         '''        const uint64_t tbPrepare=mach_absolute_time();
        if(!gpuBypass && (!tbLandscape || !tbGopConsoleKeep())) {''')
    hook('        noteSurface(surface,memory);\n        if(half) {',
         '''        const uint64_t tbPrepared=mach_absolute_time();
        noteSurface(surface,memory);
        if(half) {''')
    hook('        if(tbCanRotate && nativeFull && !gpuBypass && native_legacy_gpu_offer(',
         '''        const uint64_t tbOffer=mach_absolute_time();
        if(tbCanRotate && nativeFull && !gpuBypass && native_legacy_gpu_offer(''')
    hook('            tbPrevRows=0;shadowValid=false;gpuRequest=request;',
         '''            tbPendingTimes()={this,request,validatedMachAt(request),tbHead,tbPrepare,tbPrepared,
                              tbOffer,0,0,0,0,0};
            tbPrevRows=0;shadowValid=false;gpuRequest=request;''')
    hook('struct Args {NativeLegacyDisplay *display;int status;} args={this,status};',
         'struct Args {NativeLegacyDisplay *display;int status;uint64_t at;} args={this,status,mach_absolute_time()};')
    hook('a->display->finishGpuSwap(a->status);', 'a->display->finishGpuSwap(a->status,a->at);')
    hook('else finishGpuSwap(status);', 'else finishGpuSwap(status,args.at);')
    hook('    void finishGpuSwap(int status) {',
         '''    void finishGpuSwap(int status,uint64_t callback) {
        const uint64_t gated=mach_absolute_time();''')
    hook('        gpuRequest=nullptr;\n        if(!status)baldur_gop_rotation_done();',
         '''        BaldurPanelTimes times=tbPendingTimes();
        tbPendingTimes()={};
        times.callback=callback;
        times.gated=gated;
        gpuRequest=nullptr;
        if(!status)baldur_gop_rotation_done();''')
    hook('            finishTransfer(request,true,mach_absolute_time());return;',
         '            finishTransfer(request,true,mach_absolute_time(),&times);return;')
    hook('bool force=false,uint64_t confirmedTime=0) {',
         'bool force=false,uint64_t confirmedTime=0,BaldurPanelTimes *times=nullptr) {')
    hook('if(!retireSwap(request,force,confirmedTime)) {', 'if(!retireSwap(request,force,confirmedTime,times)) {')
    hook('bool force,uint64_t confirmedTime=0) {',
         '''bool force,uint64_t confirmedTime=0,BaldurPanelTimes *times=nullptr) {
        if(times)times->retire=mach_absolute_time();''')
    hook('        native_legacy_parent_complete_current_swap(this);\n        pendingSwapTime=0;',
         '''        if(times && !times->matches(this,request,tbValidated))times->validated=0;
        if(times)times->parent=mach_absolute_time();
        native_legacy_parent_complete_current_swap(this);
        if(times)times->returned=mach_absolute_time();
        pendingSwapTime=0;''')


def add_hw_pace(hook):
    # Only active when boot-arg tb-hw-pace=1 and vsync=120 with live dual-DSI
    # INTF counters. Default vsync=165 and polling remain completely unchanged.
    hook('        const uint64_t tbHead=mach_absolute_time();\n'
         '        if(presentNotDue(request) || tbPlaneKick(request))return;',
         '        const uint64_t tbHead=mach_absolute_time();\n'
         '        const bool tbSkipSwPace=primary && !tbExternal && tbLandscape && !tbHalfSize &&\n'
         '            !tbGopConsoleKeep() && baldur_gop_hw_pace_active(vsyncHz);\n'
         '        if((!tbSkipSwPace && presentNotDue(request)) || tbPlaneKick(request))return;')


def add_external_display(hook):
    # A second instance of the audited subclass, not another hand-built
    # vtable. Its hooks run before any primary presenter/PM side effects.
    anchor = '#include "GopDisplayLayout.h"\n'
    hook(anchor, anchor + """#include "../BaldurUsbDp/BaldurDpVideo.h"
extern "C" {
void baldur_gop_external_notify(void *, uint64_t);
void baldur_gop_probe_vsync_queues(const void *, const char *);
bool baldur_gop_send_vsync(void *, uint64_t, uint64_t, uint64_t);
bool baldur_gop_relbuf_available(void);
bool baldur_gop_relbuf_client(const void *);
bool baldur_dp_is_ready(void) __attribute__((weak_import));
bool baldur_dp_set_mode(const BaldurDpTiming *, bool) __attribute__((weak_import));
unsigned baldur_dp_desktop_snapshot(BaldurDpTiming *, unsigned *, uint8_t *, unsigned *) __attribute__((weak_import));
bool baldur_dp_external_present(const void *, uint64_t, uint32_t, uint32_t, uint32_t) __attribute__((weak_import));
bool baldur_dp_external_present_zc(void *, uint64_t, uint64_t, uint32_t, uint32_t, uint32_t) __attribute__((weak_import));
bool baldur_dp_external_slot_ready(void) __attribute__((weak_import));
bool baldur_dp_external_clean_zc(const void *, unsigned, bool, unsigned *, bool *) __attribute__((weak_import));
bool baldur_dpu_ext_smmu_zc_ready(void) __attribute__((weak_import));
void clean_dcache64(uint64_t, unsigned, int);
uint64_t baldur_dp_external_submit_seq(void) __attribute__((weak_import));
uint64_t baldur_dp_external_latched_seq(void) __attribute__((weak_import));
bool baldur_dp_external_scale(const void *, uint64_t, uint32_t, uint32_t, uint32_t, const uint32_t *, const uint32_t *) __attribute__((weak_import));
bool baldur_dp_external_blit(uint32_t, uint32_t, int (*)(volatile void *, uint64_t, uint64_t, uint32_t, uint32_t, void *), void *) __attribute__((weak_import));
}
""")
    hook('#include "BaldurOverlay.inc"', '#include "BaldurOverlay.inc"\n#include "BaldurExternal.inc"')
    anchor = 'if(display)native_baldur_gop_adopt(display);return display;}'
    hook(anchor, anchor + """
extern "C" IOService *baldur_gop_external_allocate(void) {
    auto *display = static_cast<NativeLegacyDisplay *>(native_legacy_display_allocate());
    if (display) display->tbExternal = true;
    return display;
}""")
    for signature, action in (
            ('bool start(IOService *provider)', 'return tbExtStart(provider);'),
            ('bool startHardware()', 'return tbExtBaseline();'),
            ('void stop(IOService *provider)', 'tbExtConnected=false;tbExtStopTimer();tbExtDrain();if(logicalPM){PMstop();logicalPM=false;}native_legacy_parent_stop(this,provider);return;'),
            ('void free()', 'tbExtStopTimer();if(logicalPM){PMstop();logicalPM=false;}OSSafeReleaseNULL(tbExtChild);native_legacy_parent_free(this);return;'),
            ('void registerService(IOOptionBits options=0)', 'IOService::registerService(options);return;'),
            ('IOReturn setPowerState(unsigned long ordinal,IOService *device)', 'const IOReturn rc=native_legacy_parent_set_power_state(this,ordinal,device);if(rc==kIOReturnSuccess)tbExtSetPower(ordinal!=0);return rc;'),
            ('int applyStateRequest(OriginalLegacyStateRequest *request,bool powered)', 'const int rc=native_legacy_parent_apply_state_request(this,request,powered);if(rc==0 && request && !request->skipPowered)tbExtSetPower(request->powered!=0);return rc;'),
            ('IOReturn newUserClient(task_t task,void *security,UInt32 type,IOUserClient **client)', 'return tbExtClient(task,security,type,client);'),
            ('bool getRefreshAttributes(uint64_t *words,bool fixed)', 'return tbExtRefresh(words,fixed);'),
            ('IOReturn setDigitalOutMode(uint32_t colorID,uint32_t timingID)', 'return tbExtSelect(colorID,timingID);'),
            ('bool validateSwap(const OriginalLegacySwapRequest *request)', 'return tbExtValidate(request);'),
            ('void kickSwapQueue()', 'tbExtKick();return;'),
            ('bool cancelSwapsAfterTimeout()', 'return false;'),
            ('IOReturn getDotPitch(uint32_t *pitch)', 'if(!pitch)return kIOReturnBadArgument;*pitch=tbExtCm?(tbExtWidth*254U+50U*tbExtCm)/(100U*tbExtCm):96U;return kIOReturnSuccess;')):
        anchor = '    ' + signature + ' override {'
        hook(anchor, anchor + '\n        if(tbExternal){' + action + '}\n')
    hook('attached=display->attach(self);', """attached=display->attach(self);
            if(attached && self->tbExternal) {
                display->retain();
                __atomic_store_n(&self->tbExtChild,display,__ATOMIC_RELEASE);
            }""")
    hook('    void tbClearSources() {\n        tbMirrorBlank();',
         '    void tbClearSources() {\n        if(!tbExternal)tbMirrorBlank();')
    # The family's null/drop checks precede this hook. External releases
    # require a successful source copy. Leave the primary branch intact.
    hook('if(swapID && legacyRelbufInfoEnabled())',
         'if(tbExternal)tbExtRelease(swap,swapID);\n'
         '        else if(swapID && legacyRelbufInfoEnabled())')
    for i in range(8):
        field = 'native_legacy_c2_stats[' + str(i) + ']='
        hook(field, 'if(!tbExternal)' + field)


def add_primary_async_and_vbl(hook):
    """Opt-in primary async kickSwapQueue (tb-primary-async=1, default 0) and
    non-blocking scanout wait (tb-vbl=2, default 0). Zero allocations or
    behaviour change when both flags remain at their 0 defaults."""
    hook('extern "C" void baldur_pacing_set_irq(bool);\n',
         'extern "C" void baldur_pacing_set_irq(bool);\n'
         'extern "C" bool baldur_scanout_async_requested(void);\n'
         'extern "C" void baldur_scanout_set_wake(void *);\n'
         'extern "C" void native_legacy_cancel_scanout_wait(void);\n'
         'extern "C" int native_legacy_prepare_scanout_nb(const void *,bool,uint32_t *);\n')
    hook('    IOTimerEventSource *fenceTimer=nullptr;\n',
         '    IOTimerEventSource *fenceTimer=nullptr;\n'
         '    IOTimerEventSource *tbPrimaryKickTimer=nullptr;\n'
         '    IOInterruptEventSource *tbVblWake=nullptr;\n'
         '    IOTimerEventSource *tbVblTimer=nullptr;\n'
         '    bool tbPrimaryKickArmed=false,tbPrimaryKicking=false,tbPrimaryKickPending=false,tbPrimaryKickDirect=false;\n'
         '    bool tbVblFromTimeout=false;\n'
         '    static bool tbPrimaryAsyncEnabled() {\n'
         '        static int cached=-1;\n'
         '        if(cached<0) {\n'
         '            unsigned v=1;\n'
         '            PE_parse_boot_argn("tb-primary-async",&v,sizeof(v));\n'
         '            cached=(v!=0)?1:0;\n'
         '        }\n'
         '        return cached!=0;\n'
         '    }\n'
         '    void tbPrimaryKick() {\n'
         '        if(tbPrimaryKicking){tbPrimaryKickPending=true;return;}\n'
         '        if(!tbPrimaryKickArmed && tbPrimaryKickTimer) {\n'
         '            tbPrimaryKickArmed=true;\n'
         '            tbPrimaryKickTimer->setTimeoutUS(1);\n'
         '        }\n'
         '    }\n'
         '    void tbPrimaryKickRun() {\n'
         '        tbPrimaryKickArmed=false;\n'
         '        if(tbPrimaryKicking){tbPrimaryKickPending=true;return;}\n'
         '        tbPrimaryKicking=true;\n'
         '        tbPrimaryKickPending=false;\n'
         '        tbPrimaryKickDirect=true;\n'
         '        kickSwapQueue();\n'
         '        tbPrimaryKickDirect=false;\n'
         '        tbPrimaryKicking=false;\n'
         '        if(tbPrimaryKickPending && !tbPrimaryKickArmed && tbPrimaryKickTimer) {\n'
         '            tbPrimaryKickPending=false;\n'
         '            tbPrimaryKickArmed=true;\n'
         '            tbPrimaryKickTimer->setTimeoutUS(1);\n'
         '        }\n'
         '    }\n'
         '    static void tbPrimaryKickFired(OSObject *owner,IOTimerEventSource *timer) {\n'
         '        auto *d=static_cast<NativeLegacyDisplay *>(owner);\n'
         '        if(timer==d->tbPrimaryKickTimer)d->tbPrimaryKickRun();\n'
         '    }\n'
         '    static void tbVblWakeFired(OSObject *owner,IOInterruptEventSource *source,int) {\n'
         '        auto *d=static_cast<NativeLegacyDisplay *>(owner);\n'
         '        if(source!=d->tbVblWake)return;\n'
         '        d->tbVblFromTimeout=false;\n'
         '        d->kickOnce();\n'
         '    }\n'
         '    static void tbVblTimerFired(OSObject *owner,IOTimerEventSource *timer) {\n'
         '        auto *d=static_cast<NativeLegacyDisplay *>(owner);\n'
         '        if(timer!=d->tbVblTimer)return;\n'
         '        d->tbVblFromTimeout=true;\n'
         '        d->kickOnce();\n'
         '        d->tbVblFromTimeout=false;\n'
         '    }\n'
         '    void tbEnterPanelStandby() {\n'
         '        if(tbExternal)return;\n'
         '        if(auto *wl=getWorkLoop()) {\n'
         '            wl->runAction([](OSObject *o,void*,void*,void*,void*)->IOReturn {\n'
         '                auto *d=static_cast<NativeLegacyDisplay *>(o);\n'
         '                d->tbPrimaryCancelAsync();\n'
         '                d->tbPlaneDrop();\n'
         '                d->tbMirrorBlank();\n'
         '                return kIOReturnSuccess;\n'
         '            },this);\n'
         '        } else {\n'
         '            tbPrimaryCancelAsync();\n'
         '            tbPlaneDrop();\n'
         '            tbMirrorBlank();\n'
         '        }\n'
         '    }\n'
         '    void tbPrimaryCancelAsync() {\n'
         '        tbPrimaryKickArmed=false;\n'
         '        tbPrimaryKickPending=false;\n'
         '        if(tbPrimaryKickTimer)tbPrimaryKickTimer->cancelTimeout();\n'
         '        if(tbVblTimer)tbVblTimer->cancelTimeout();\n'
         '        native_legacy_cancel_scanout_wait();\n'
         '    }\n'
         '    void tbPrimaryStopAsync() {\n'
         '        tbPrimaryCancelAsync();\n'
         '        if(tbVblWake) {\n'
         '            baldur_scanout_set_wake(nullptr);\n'
         '            tbVblWake->disable();\n'
         '            if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(tbVblWake);\n'
         '            OSSafeReleaseNULL(tbVblWake);\n'
         '        }\n'
         '        if(tbVblTimer) {\n'
         '            if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(tbVblTimer);\n'
         '            OSSafeReleaseNULL(tbVblTimer);\n'
         '        }\n'
         '        if(tbPrimaryKickTimer) {\n'
         '            if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(tbPrimaryKickTimer);\n'
         '            OSSafeReleaseNULL(tbPrimaryKickTimer);\n'
         '        }\n'
         '    }\n')
    hook('            if(timer && loop->addEventSource(timer)==kIOReturnSuccess)fenceTimer=timer;\n'
         '            else OSSafeReleaseNULL(timer);\n'
         '        }\n',
         '            if(timer && loop->addEventSource(timer)==kIOReturnSuccess)fenceTimer=timer;\n'
         '            else OSSafeReleaseNULL(timer);\n'
         '        }\n'
         '        if(!tbExternal && primary) {\n'
         '            IOWorkLoop *loop=getWorkLoop();\n'
         '            if(loop && !tbPrimaryKickTimer && tbPrimaryAsyncEnabled()) {\n'
         '                IOTimerEventSource *kt=IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::tbPrimaryKickFired);\n'
         '                if(kt && loop->addEventSource(kt)==kIOReturnSuccess)tbPrimaryKickTimer=kt;\n'
         '                else OSSafeReleaseNULL(kt);\n'
         '            }\n'
         '            if(loop && !tbVblWake && !tbVblTimer && baldur_scanout_async_requested()) {\n'
         '                IOInterruptEventSource *vw=IOInterruptEventSource::interruptEventSource(this,&NativeLegacyDisplay::tbVblWakeFired);\n'
         '                IOTimerEventSource *vt=IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::tbVblTimerFired);\n'
         '                if(vw && vt && loop->addEventSource(vw)==kIOReturnSuccess) {\n'
         '                    if(loop->addEventSource(vt)==kIOReturnSuccess) {\n'
         '                        tbVblWake=vw;tbVblTimer=vt;\n'
         '                        baldur_scanout_set_wake(tbVblWake);\n'
         '                        tbVblWake->enable();\n'
         '                    } else {\n'
         '                        loop->removeEventSource(vw);\n'
         '                        OSSafeReleaseNULL(vw);OSSafeReleaseNULL(vt);\n'
         '                    }\n'
         '                } else {\n'
         '                    OSSafeReleaseNULL(vw);OSSafeReleaseNULL(vt);\n'
         '                }\n'
         '            }\n'
         '        }\n')
    hook('    void kickSwapQueue() override {\n        if(tbExternal){tbExtKick();return;}\n',
         '    void kickSwapQueue() override {\n        if(tbExternal){tbExtKick();return;}\n'
         '        if(tbPrimaryKickTimer && !tbPrimaryKickDirect && tbPrimaryAsyncEnabled()){tbPrimaryKick();return;}\n')
    hook('        if(!gpuBypass && (!tbLandscape || !tbGopConsoleKeep())) {\n            if(!native_legacy_prepare_scanout())',
         '        if(!gpuBypass && (!tbLandscape || !tbGopConsoleKeep())) {\n'
         '            int tbVblReady=-1;\n'
         '            if(!tbExternal && tbVblWake && tbVblTimer) {\n'
         '                uint32_t tbVblRetryUs=0;\n'
         '                const bool tbVblTimed=tbVblFromTimeout;\n'
         '                tbVblFromTimeout=false;\n'
         '                tbVblReady=native_legacy_prepare_scanout_nb(request,tbVblTimed,&tbVblRetryUs);\n'
         '                if(tbVblReady==0) {\n'
         '                    if(tbVblRetryUs)tbVblTimer->setTimeoutUS(tbVblRetryUs);\n'
         '                    return;\n'
         '                }\n'
         '                tbVblTimer->cancelTimeout();\n'
         '            }\n'
         '            if(tbVblReady<0 && !native_legacy_prepare_scanout())')
    hook('        stopVsync();tbClearSources();\n',
         '        stopVsync();tbPrimaryStopAsync();tbClearSources();\n')
    hook('stopVsync();tbPlaneStop();tbClearSources();if(logicalPM)',
         'stopVsync();tbPrimaryStopAsync();tbPlaneStop();tbClearSources();if(logicalPM)')
    hook('        tbPlaneDrop();\n        tbMirrorBlank();\n',
         '        tbPrimaryCancelAsync();\n        tbPlaneDrop();\n        tbMirrorBlank();\n')


def add_panel_modes(hook):
    """Expose discrete built-in panel refresh rates (165/144/120/90/60 Hz, default 165 Hz)
    to macOS System Settings -> Displays via IOAV TimingElements + DisplayID 2.0 Type VII EDID
    and route setDigitalOutMode(100, timingID) to SM8850P DPU13+DSI fixed-clock dfps_custom."""
    hook('extern "C" void native_legacy_cancel_scanout_wait(void);\n',
         'extern "C" void native_legacy_cancel_scanout_wait(void);\n'
         'extern "C" void baldur_gop_scanout_rate_reset(void);\n'
         '#include "BaldurPanelModeData.h"\n')
    hook('#include "BaldurExternal.inc"',
         '#include "BaldurExternal.inc"\n#include "BaldurPanelModes.inc"')
    hook('if(valid && !publishDisplayAttributes(width,height))IOLog("NativeLegacyDisplay: display attributes not published\\n");',
         'if(valid)tbPanelInitModes();\n'
         '                if(valid && !publishDisplayAttributes(width,height))IOLog("NativeLegacyDisplay: display attributes not published\\n");')
    hook('    bool publishDisplayAttributes(uint32_t width,uint32_t height) {\n'
         '        unsigned hz=60;PE_parse_boot_argn("vsync",&hz,sizeof(hz));if(!hz || hz>240)hz=60;',
         '    bool publishDisplayAttributes(uint32_t width,uint32_t height) {\n'
         '        if(!tbExternal)return tbPanelPublishModes(width,height);\n'
         '        unsigned hz=60;PE_parse_boot_argn("vsync",&hz,sizeof(hz));if(!hz || hz>240)hz=60;')
    hook('        OSData *data=OSData::withBytes(edid,sizeof(edid));',
         '        if(!tbExternal && tbPanelModesReady)(void)tbPanelBuildEdid(edid,width,height);\n'
         '        OSData *data=OSData::withBytes(edid,sizeof(edid));')
    hook('    void startVsync() {\n'
         '        unsigned hz=native_legacy_refresh_hz();',
         '    void startVsync() {\n'
         '        unsigned hz=(!tbExternal && tbPanelModesReady)?tbPanelActiveHz():native_legacy_refresh_hz();')
    hook('        unsigned hz=native_legacy_refresh_hz();\n'
         '        if(primary && hz>60 && hz<=240)native_legacy_set_refresh_properties(this);',
         '        unsigned hz=(!tbExternal && tbPanelModesReady)?tbPanelActiveHz():native_legacy_refresh_hz();\n'
         '        if(primary && hz>=30 && hz<=240)native_legacy_set_refresh_properties(this);')
    hook('    bool getRefreshAttributes(uint64_t *words,bool fixed) override {\n'
         '        if(tbExternal){return tbExtRefresh(words,fixed);}\n',
         '    bool getRefreshAttributes(uint64_t *words,bool fixed) override {\n'
         '        if(tbExternal){return tbExtRefresh(words,fixed);}\n'
         '        if(tbPanelModesReady)return tbPanelRefresh(words,fixed);\n')
    hook('    IOReturn setDigitalOutMode(uint32_t colorID,uint32_t timingID) override {\n'
         '        if(tbExternal){return tbExtSelect(colorID,timingID);}\n',
         '    IOReturn setDigitalOutMode(uint32_t colorID,uint32_t timingID) override {\n'
         '        if(tbExternal){return tbExtSelect(colorID,timingID);}\n'
         '        if(tbPanelModesReady)return tbPanelSelect(colorID,timingID);\n')
    hook('        stopVsync();tbPrimaryStopAsync();tbClearSources();\n',
         '        tbPanelCleanup();stopVsync();tbPrimaryStopAsync();tbClearSources();\n')
    hook('stopVsync();tbPrimaryStopAsync();tbPlaneStop();tbClearSources();if(logicalPM)',
         'tbPanelCleanup();stopVsync();tbPrimaryStopAsync();tbPlaneStop();tbClearSources();if(logicalPM)')
    hook('extern "C" IOService *baldur_gop_external_allocate(void) {\n'
         '    auto *display = static_cast<NativeLegacyDisplay *>(native_legacy_display_allocate());\n'
         '    if (display) display->tbExternal = true;\n'
         '    return display;\n'
         '}',
         'extern "C" IOService *baldur_gop_external_allocate(void) {\n'
         '    auto *display = static_cast<NativeLegacyDisplay *>(native_legacy_display_allocate());\n'
         '    if (display) display->tbExternal = true;\n'
         '    return display;\n'
         '}\n'
         'extern "C" void baldur_gop_panel_rate_changed(uint32_t hz,uint32_t generation,int status) {\n'
         '    NativeLegacyDisplay *d=NativeLegacyDisplay::tbPrimaryPanelSlot();\n'
         '    if(!d || hz<30U || hz>240U)return;\n'
         '    struct SyncArgs {uint32_t hz,gen;int status;} args={hz,generation,status};\n'
         '    if(IOWorkLoop *wl=d->getWorkLoop()) {\n'
         '        wl->runAction([](OSObject *o,void *a0,void *,void *,void *)->IOReturn {\n'
         '            auto *a=static_cast<SyncArgs *>(a0);\n'
         '            static_cast<NativeLegacyDisplay *>(o)->tbPanelReconcileGated(a->hz,a->gen,a->status);\n'
         '            return kIOReturnSuccess;\n'
         '        },d,&args);\n'
         '    } else {\n'
         '        d->tbPanelReconcileGated(hz,generation,status);\n'
         '    }\n'
         '}')


def add_dp_mirror(board_hook):
    # Keep the USB/DP driver optional. The DP worker owns its scanout slots;
    # offer() finishes reading the borrowed pixels before the swap can retire.
    board_hook('extern "C" void baldur_gop_rotation_done(void);\n',
               'extern "C" void baldur_gop_rotation_done(void);\n'
               'extern "C" bool baldur_dp_mirror_wants_frame(void) __attribute__((weak_import));\n'
               'extern "C" void baldur_dp_mirror_offer(const void *,uint64_t,uint32_t,uint32_t,uint32_t) __attribute__((weak_import));\n'
               'extern "C" void baldur_dp_mirror_blank(void) __attribute__((weak_import));\n')
    board_hook('    void tbClearSources() {\n', r'''    bool tbMirrorWanted() const {
        return primary && tbLandscape && !tbHalfSize && !gPanelBlanked &&
            !__atomic_load_n(&native_legacy_panel_off,__ATOMIC_ACQUIRE) &&
            &baldur_dp_mirror_wants_frame && &baldur_dp_mirror_offer && &baldur_dp_mirror_blank &&
            baldur_dp_mirror_wants_frame();
    }
    void tbMirrorBlank() {
        if(primary && &baldur_dp_mirror_blank)baldur_dp_mirror_blank();
    }
    uint64_t tbMirrorMapNs=0,tbMirrorFlushNs=0,tbMirrorOfferNs=0,tbMirrorPeakNs=0;
    unsigned tbMirrorSamples=0;
    void tbMirrorGpu(const OriginalLegacySwapRequest *request) {
        // The GPU presenter accepts only full, zero-offset, landscape BGRA.
        // Re-read the still-owned source after Metal completes its rotation.
        if(!tbMirrorWanted())return;
        OSObject *surface=nullptr;
        memcpy(&surface,reinterpret_cast<const unsigned char *>(request)+kRequestSurfaces,sizeof(surface));
        constexpr uint32_t width=BALDUR_GOP_PANEL_HEIGHT,height=BALDUR_GOP_PANEL_WIDTH;
        if(!surface || !surface->metaCast("IOSurface") ||
           !nativeBgra(native_legacy_surface_format(surface),native_legacy_surface_planes(surface)) ||
           native_legacy_surface_width(surface)<width || native_legacy_surface_height(surface)<height ||
           native_legacy_surface_base_offset(surface))return;
        IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
        const uint64_t stride=native_legacy_surface_stride(surface);
        if(!memory || !memory->metaCast("IOMemoryDescriptor") || (stride&3u) || stride>UINT32_MAX/height ||
           !native_legacy_surface_bounds(width,height,stride,native_legacy_surface_allocation(surface),memory->getLength()))return;
        const uint64_t bytes=stride*height;
        const uint64_t start=mach_absolute_time();
        IOMemoryMap *source=tbMapSource(memory);
        if(!source || !source->getVirtualAddress() || source->getLength()<bytes)return;
        const uint64_t mapped=mach_absolute_time();
        const void *pixels=reinterpret_cast<const void *>(source->getVirtualAddress());
        flush_dcache64((addr64_t)pixels,(unsigned)bytes,false);
        const uint64_t flushed=mach_absolute_time();
        baldur_dp_mirror_offer(pixels,bytes,uint32_t(stride),width,height);
        const uint64_t returned=mach_absolute_time();
        // One primary workloop. Keep per-offer sampling out of the DP worker.
        uint64_t a=0,b=0,c=0;
        absolutetime_to_nanoseconds(mapped-start,&a);
        absolutetime_to_nanoseconds(flushed-mapped,&b);
        absolutetime_to_nanoseconds(returned-flushed,&c);
        tbMirrorMapNs+=a;tbMirrorFlushNs+=b;tbMirrorOfferNs+=c;
        if(a+b+c>tbMirrorPeakNs)tbMirrorPeakNs=a+b+c;
        if(++tbMirrorSamples==120) {
            IOLog("BALDUR GopDisplay: mirror sample=120 map_us=%u flush_us=%u offer_us=%u max_total_us=%u\n",
                  unsigned(tbMirrorMapNs/120000),unsigned(tbMirrorFlushNs/120000),
                  unsigned(tbMirrorOfferNs/120000),unsigned(tbMirrorPeakNs/1000));
            tbMirrorSamples=0;
            tbMirrorMapNs=tbMirrorFlushNs=tbMirrorOfferNs=tbMirrorPeakNs=0;
        }
    }
    void tbClearSources() {
        tbMirrorBlank();
''')
    # The earlier gpuRetired branch has already released the IOSurface. A
    # failed GPU copy will retry via the CPU path and must not be sampled here.
    board_hook('        if(status==0) {\n            native_legacy_transfer_observed(kIOReturnSuccess,request,gpuLength);',
               '        if(status==0) {\n            tbMirrorGpu(request);\n'
               '            native_legacy_transfer_observed(kIOReturnSuccess,request,gpuLength);')
    # Reuse the CPU path's validated, cache-maintained plane after a successful
    # panel copy. Skip partial updates and half-float or resampled surfaces.
    board_hook('                native_legacy_copy_timing_observed(copyEnd-copyStart,changed*1024ull);\n',
               '                native_legacy_copy_timing_observed(copyEnd-copyStart,changed*1024ull);\n'
               '                if(nativeFull && !copyHalf && !(stride&3u) && uint64_t(stride)*height<=bytes && tbMirrorWanted())\n'
               '                    baldur_dp_mirror_offer(pixels,uint64_t(stride)*height,stride,width,height);\n')
    board_hook('            stat(8);note(8,-1,request);\n',
               '            stat(8);note(8,-1,request);\n            tbMirrorBlank();\n')
    board_hook('            native_legacy_power_transition(ordinal!=0);\n',
               '            if(ordinal==0)tbMirrorBlank();\n            native_legacy_power_transition(ordinal!=0);\n')
    board_hook('    bool cancelSwapsAfterTimeout() override {\n        tbPlaneDrop();\n',
               '    bool cancelSwapsAfterTimeout() override {\n        tbPlaneDrop();\n        tbMirrorBlank();\n')


def transform_presenter(source):
    # Leave the pinned framework unchanged. Existing clients use selectors
    # 0..3 and the normal 48-byte swap. Selector 4 is opt-in on the log entry.
    text = source.read_text()
    def hook(old, new):
        nonlocal text
        if text.count(old) != 1:
            raise SystemExit('Unrecognized NativeGOPPresenter anchor: ' + old[:72])
        text = text.replace(old, new)

    hook('#include "NativeGOPWire.h"', '''#include "NativeGOPWire.h"
struct BaldurMirrorSwap { NGPSwap swap; uint32_t layout, slot; };
static_assert(sizeof(BaldurMirrorSwap)==56, "Baldur mirror ABI");
extern "C" IOMemoryDescriptor *baldur_dp_scanout_memory(void) __attribute__((weak_import));
extern "C" unsigned baldur_dp_gpu_acquire(uint64_t,uint32_t *) __attribute__((weak_import));
extern "C" void baldur_dp_gpu_finish(uint64_t,int) __attribute__((weak_import));''')
    hook('bool opened=false;', 'bool opened=false,mirrorMapped=false;')
    hook('uint64_t timeoutMs,NGPSwap *);', 'uint64_t timeoutMs,NGPSwap *,BaldurMirrorSwap *mirror=nullptr);')
    hook('uint64_t timeoutMs,NGPSwap *out) {', 'uint64_t timeoutMs,NGPSwap *out,BaldurMirrorSwap *mirror) {')
    hook('out->reserved=id;', '''out->reserved=id;
    // This gate also protects complete/abandon. No DP worker locks here.
    if(mirror && format==NGP_BGRX8888 && width==3040 && height==1904 && stride>=3040*4 &&
       !(stride&3) && stride<=out->bytes/height && &baldur_dp_gpu_acquire && &baldur_dp_gpu_finish)
        mirror->layout=baldur_dp_gpu_acquire(sequence,&mirror->slot);''')
    hook('completeSwap(uint64_t sequence,int status);', 'completeSwap(uint64_t sequence,int status,bool mirrored=false);')
    hook('completeSwap(uint64_t sequence,int status) {', 'completeSwap(uint64_t sequence,int status,bool mirrored) {')
    hook('auto done=swap;swap={};\n    IOLockUnlock(gate);\n    OSSafeReleaseNULL(done.map);done.memory->release();',
         '''auto done=swap;swap={};
    if(&baldur_dp_gpu_finish)baldur_dp_gpu_finish(sequence,!status && mirrored ? 1 : 0);
    IOLockUnlock(gate);
    OSSafeReleaseNULL(done.map);done.memory->release();''')
    hook('gpuClient=false;\n    auto done=swap;', '''gpuClient=false;
    if(&baldur_dp_gpu_finish)baldur_dp_gpu_finish(swap.sequence,-1);
    auto done=swap;''')
    hook('NGPWait q={};NGPSwap swap={};memcpy(&q,a->structureInput,sizeof(q));', '''NGPWait q={};NGPSwap swap={};memcpy(&q,a->structureInput,sizeof(q));
    if(a->structureOutputSize==sizeof(BaldurMirrorSwap)) {
        if(!__atomic_load_n(&client->mirrorMapped,__ATOMIC_ACQUIRE))return kIOReturnNotReady;
        BaldurMirrorSwap pair={};
        IOReturn rc=client->controller->waitSwap(client->task,q.timeout_ms,&pair.swap,&pair);
        if(rc==kIOReturnSuccess)memcpy(a->structureOutput,&pair,sizeof(pair));
        return rc;
    }''')
    hook('client->controller->completeSwap(q.sequence,(int)q.status);',
         'client->controller->completeSwap(q.sequence,(int)q.status,q.reserved==1);')
    hook('{completeAction,0,sizeof(NGPComplete),0,0}};', '''{completeAction,0,sizeof(NGPComplete),0,0},
                                                    {waitAction,0,sizeof(NGPWait),0,sizeof(BaldurMirrorSwap)}};''')
    hook('if(selector>=4)', 'if(selector>=5)')
    hook('if(type>NGP_MEMORY_SCANOUT_RW || !options || !memory)return kIOReturnBadArgument;', '''
    if(!options || !memory || type>2)return kIOReturnBadArgument;
    if(type==2) {
        if(!opened || !controller || !controller->online || !controller->gpuMode ||
           !&baldur_dp_scanout_memory)return kIOReturnUnsupported;
        *memory=baldur_dp_scanout_memory();
        if(!*memory)return kIOReturnUnsupported;
        *options=(*options & ~kIOMapCacheMask) | kIOMapWriteCombineCache;
        __atomic_store_n(&mirrorMapped,true,__ATOMIC_RELEASE);
        return kIOReturnSuccess;
    }''')
    return text


def main():
    device, tree, framework, _ = resolve_context()
    gop_dir = framework / 'drivers/GopFramebuffer'
    # The framework checkout records the pinned submodule commit as its gitlink.
    expected_gop = subprocess.check_output(
        ['git', '-C', str(framework), 'rev-parse', 'HEAD:drivers/GopFramebuffer'],
        text=True).strip()
    if revision(gop_dir) != expected_gop:
        raise SystemExit('Initialize the pinned drivers/GopFramebuffer submodule before native build')

    records = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
    cpp_record_path = records / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
    if not cpp_record_path.is_file():
        raise SystemExit(f'Missing compile record: {cpp_record_path}')
    cpp_record = json.loads(cpp_record_path.read_text().strip().rstrip(','))

    target = helper('baldur_gop_target', framework / 'scripts/kernel_target.py')

    fixture_path = device / 'scripts' / FIXTURE
    abi = json.loads(fixture_path.read_text())
    if abi['kernelcache_sha256'] != FIXTURE_KERNELCACHE_SHA256:
        raise SystemExit('Fixture is not the pinned 26C5035r kernelcache')
    if len(abi['slots']) != 483 or abi['base_slots'] != 272 or int(abi['instance_size'], 16) != 0x23A0:
        raise SystemExit('Fixture shape does not match 26C5035r IOMobileFramebufferLegacy ABI')
    if abi['slots'][382][0] != abi['bindings']['_native_legacy_hotplug_notify']:
        raise SystemExit('External hotplug slot does not match the pinned family binding')
    # The macOS timing query at 470 does not cancel pending requests.
    cleanup = '__ZN25IOMobileFramebufferLegacy25clear_up_swap_queue_gatedEv'
    if (abi['methods'].get('clear_up_swap_queue_gated') != 471
            or abi['slots'][471][0] != abi['bindings'][cleanup]):
        raise SystemExit('Swap cleanup slot does not match the pinned family binding')
    report = {
        'fixture_sha256': sha(fixture_path),
        'instance_size': abi['instance_size'],
        'slot_count': len(abi['slots']),
        'diversity': hashlib.sha256(json.dumps(abi['slots']).encode()).hexdigest(),
        'surface_accessors': {},
    }

    # XNU's build-xnu-4k-baseline.sh force-loads this exact owned archive when
    # XNU_NATIVE_LEGACY_DISPLAY=1 (CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y) and
    # verifies its build-report.json archive/source hashes before linking.
    output = tree / 'build/native-legacy-display'
    output.mkdir(parents=True, exist_ok=True)
    archive = output / 'libNativeLegacyDisplay.late.a'
    archive.unlink(missing_ok=True)

    generate_abi_header(output / 'OriginalLegacyFramebufferABI.h', abi)
    gen_display = output / DISPLAY_SOURCE
    gen_display.write_text(transform_display(gop_dir / DISPLAY_SOURCE))
    presenter = output / 'NativeGOPPresenter.cpp'
    presenter.write_text(transform_presenter(gop_dir / presenter.name))

    includes = [output, gop_dir, device / 'package/BaldurGopDisplay', tree / '.cache/xnu-work/osfmk',
                tree / '.cache/xnu-work/libkern', device / 'package']
    objects = []
    for path, extra_flags in ((gen_display, ['-DNATIVE_LEGACY_MACOS=1']),
                              (presenter, [])):
        obj = output / (path.stem + '.o')
        command = build_compile_cmd(cpp_record, path, obj, includes, extra_flags)
        command = ['--target=arm64e-apple-ios27.0' if v.startswith('--target=') else v for v in command]
        result = subprocess.run(command, cwd=cpp_record['directory'], text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (output / (path.stem + '.log')).write_text(result.stdout)
        if result.returncode:
            raise SystemExit(f'{path.name}:\n{result.stdout[-8000:]}')
        target.check_object(obj.read_bytes(), path.name)
        if path.name in (DISPLAY_SOURCE, 'NativeGOPPresenter.cpp'):
            init = '__GLOBAL__sub_I_' + path.name
            late = obj.with_suffix('.late.o')
            defer_constructor(obj, late, init)
            target.check_object(late.read_bytes(), path.name + ' deferred')
            undef = subprocess.check_output(['xcrun', 'nm', '-u', str(late)], text=True)
            bad = [line for line in undef.splitlines()
                   if 'IOMobileFramebuffer' in line or 'IOAV' in line or 'IOAVElement' in line]
            if bad:
                raise SystemExit('Unexpected undefined IOMobileFramebuffer symbols:\n' + '\n'.join(bad))
            obj = late
        objects.append(obj)

    # Audit the compiled vtable slot by slot before the bootstrap is compiled: the
    # owned set and the IOService slot indices come from what clang actually emitted.
    #
    # The fixture's base_slots is the macOS 26C5035r IOService vtable prefix (272).
    # The same family layout is compiled against the target's own IOService headers,
    # whose vtable can be shorter (iPadOS 27.0.1: 168); the 211 family slots keep
    # their exact relative order and diverge only by that prefix difference.
    data = objects[0].read_bytes()
    sections, symbols = object_layout(data)
    fixture_base = abi['base_slots']
    legacy_count = len(abi['slots']) - fixture_base
    probe = object_vtable(data, sections, symbols, '__ZTV19NativeLegacyDisplay', len(abi['slots']) + 256)
    prefix = next((index for index, entry in enumerate(probe) if entry is None), len(probe))
    vtable_va = next(symbol['value'] for symbol in symbols if symbol['name'] == '__ZTV19NativeLegacyDisplay')
    compiled_base = prefix - legacy_count
    if compiled_base <= 0:
        raise SystemExit(
            f'Cannot derive the compiled IOService prefix from __ZTV19NativeLegacyDisplay: '
            f'contiguous authenticated entries={prefix} legacy={legacy_count} vtable=0x{vtable_va:x}')
    entries = probe[:prefix]
    print(f'gop-display vtable: fixture_base={fixture_base} compiled_base={compiled_base} '
          f'legacy={legacy_count} total={prefix}')
    fixture_diversities = [int(diversity, 16) for _, diversity in abi['slots']]
    owned, guards, ioservice, failures = [], [], {}, []
    ioservice_diversity = {}
    owned_labels = {abi['names'][name][0] if name in abi['names'] else name for name in abi['methods']}
    for k in range(legacy_count):
        index = compiled_base + k
        slot = fixture_base + k
        symbol, discriminator = entries[index]
        if discriminator != fixture_diversities[slot] and slot not in REBOUND_SLOTS:
            failures.append(f'legacy slot {slot} (compiled {index}): diversity '
                            f'{discriminator:#x} != fixture {fixture_diversities[slot]:#x} ({symbol})')
        label = demangled_label(symbol)
        if label is not None and label in owned_labels:
            owned.append(index)
        else:
            guards.append(index)
    for index in range(compiled_base):
        symbol, discriminator = entries[index]
        label = demangled_label(symbol)
        if label in IOSERVICE_SLOTS:
            # pl43 owned these six IOService slots without checking them. The
            # runtime re-signs their entries with baldur_gop_slot_diversity[index]
            # because every call site builds its PAC modifier from that slot
            # address and that 16-bit discriminator; if clang emitted anything
            # else for the override, the very first virtual call through
            # IOService (start/registerService/retain path) traps on the tablet.
            # The discriminator is clang's own (the override carries `override`,
            # so it must match the base declaration); it differs from fixture base
            # slots when the target IOService has a different vtable layout.
            if label in ioservice:
                raise SystemExit(f'IOService::{label} appears at slots '
                                 f'{ioservice[label]} and {index}')
            ioservice[label] = index
            ioservice_diversity[label] = discriminator
    if failures:
        raise SystemExit('\n'.join(failures[:8]))
    expected_owned = {compiled_base + (slot - fixture_base) for slot in abi['methods'].values()}
    if set(owned) != expected_owned:
        raise SystemExit(f'Owned slots {sorted(owned)} differ from the classified methods {sorted(expected_owned)} '
                         f'(fixture base {fixture_base}, compiled base {compiled_base})')
    if len(set(owned) | set(guards)) != legacy_count:
        raise SystemExit('Legacy slot coverage is not exact')
    for name in IOSERVICE_SLOTS:
        if name not in ioservice:
            raise SystemExit(f'IOService::{name} slot was not located in the owned vtable')
    diversities = [discriminator for _, discriminator in entries]

    generate_traits(output / 'GopDisplayTraits.h', abi, sorted(owned), ioservice, compiled_base, diversities)
    # M3 runs NativeSoftGpu + NativeSoftMetal only: there is no Adreno hardware
    # driver archive for the SM8850P, so no Adreno macro is defined and
    # GopDisplaySupport.cpp owns the fallback fence/trace stubs.
    for source in (device / 'package/BaldurGopDisplay/GopDisplayStart.cpp', device / 'package/BaldurGopDisplay/GopDisplaySupport.cpp', device / 'package/BaldurGopDisplay/GopDisplayProbe.cpp', output / 'GopDisplayTraits.cpp'):
        obj = output / (source.stem + '.o')
        # Let clang specialize fixed-size tile copies and comparisons.
        # build_compile_cmd keeps the kernel's general-register-only ABI.
        stage_flags = ['-O2'] if source.name == 'GopDisplaySupport.cpp' else []
        command = build_compile_cmd(cpp_record, source, obj, includes, stage_flags)
        command = ['--target=arm64e-apple-ios27.0' if v.startswith('--target=') else v for v in command]
        result = subprocess.run(command, cwd=cpp_record['directory'], text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (output / (source.stem + '.log')).write_text(result.stdout)
        if result.returncode:
            raise SystemExit(f'{source.name}:\n{result.stdout[-8000:]}')
        target.check_object(obj.read_bytes(), source.name)
        objects.append(obj)

    # No definition and no reference to any original class symbol may survive.
    undefined = subprocess.check_output(['xcrun', 'nm', '-gU', *map(str, objects)], text=True)
    for original in ('IOMobileFramebufferLegacy', 'IOMobileFramebuffer', 'IOAVElement',
                     'native_legacy_surface_create', 'native_legacy_surface_allocate'):
        if original in undefined:
            raise SystemExit(f'Archive references an original family symbol: {original}')
    defined = subprocess.check_output(['xcrun', 'nm', '-g', '-U', '-n', *map(str, objects)], text=True)
    for symbol in ('__ZTV19NativeLegacyDisplay', '__ZN19NativeLegacyDisplay10gMetaClassE',
                   '_native_gop_presenter_create', '_native_gop_gpu_offer',
                   '_native_baldur_legacy_parent', '_native_baldur_gop_display_start'):
        if sum(line.endswith(' ' + symbol) for line in defined.splitlines()) != 1:
            raise SystemExit(f'{symbol} is not defined exactly once in the archive')

    coalesce_weak_for_fixup_chains(tree, output, objects, 'native-legacy-display')
    pack_archive_and_invalidate(tree, archive, objects, 'native-legacy-display')
    digest = sha256_file(archive)

    def record_source(path: Path) -> tuple[str, str]:
        resolved = path.resolve()
        try:
            relative = resolved.relative_to(tree.resolve())
        except ValueError:
            # Device package and framework driver sources live outside the
            # assembled tree. The framework validates report names as
            # (root / name), where an absolute name replaces root, so record
            # their absolute path exactly like upstream sheng-gop27.py's
            # source_name() fallback.
            if resolved.is_file():
                return str(resolved), sha256_file(resolved)
            raise SystemExit(f'Cannot record the archive source: {path} is not a file')
        if not (tree / relative).is_file():
            raise SystemExit(f'Cannot record the archive source inside the resolved tree: {path}')
        return str(relative), sha256_file(tree / relative)

    source_paths: list[Path] = [
        Path(__file__).resolve(),
        tree / 'scripts/baldur_archive_util.py',
        tree / 'scripts/legacy-display-26C5035r.json',
        output / 'OriginalLegacyFramebufferABI.h',
        gen_display,
        presenter,
        output / 'GopDisplayTraits.h',
        output / 'GopDisplayTraits.cpp',
    ]
    source_paths += sorted(p for p in (device / 'package/BaldurGopDisplay').iterdir() if p.is_file())
    source_paths += sorted(p for p in gop_dir.iterdir() if p.is_file() and p.suffix in ('.cpp', '.h'))
    source_sha256 = dict(record_source(p) for p in source_paths)

    (output / 'build-report.json').write_text(json.dumps({
        'archive': str(archive),
        'archive_sha256': digest,
        'source_sha256': source_sha256,
        'layout_header_sha256': sha(device / 'package/BaldurGopDisplay/GopDisplayLayout.h'),
        'gop_revision': expected_gop,
        'fixture_sha256': report.get('fixture_sha256', sha(fixture_path)),
        'instance_size': report.get('instance_size', abi['instance_size']),
        'slot_count': len(abi['slots']),
        'compiled_base_slots': compiled_base,
        'compiled_slot_count': len(entries),
        'diversity_sha256': report.get('diversity', ''),
        'owned_slots': sorted(owned),
        'guard_slots': len(guards),
        'ioservice_slots': ioservice,
        'ioservice_diversity': {name: f'{value:#06x}'
                                for name, value in sorted(ioservice_diversity.items())},
        'rebound_slots': list(REBOUND_SLOTS),
        'surface_accessors': report.get('surface_accessors', {}),
        'objects_sha256': {o.name: sha(o) for o in objects},
    }, indent=2) + '\n')

    print(f'BALDUR GopFramebuffer archive passed: {archive} ({digest[:12]})')


if __name__ == '__main__':
    main()
