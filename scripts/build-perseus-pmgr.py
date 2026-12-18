#!/usr/bin/env python3
import json, os, struct, subprocess, sys
from pathlib import Path

def _find_unixnu_root(start: Path) -> Path:
    env_root = os.environ.get('UNIXNU_ROOT')
    if env_root:
        return Path(env_root)
    for base in (start, *start.parents):
        if (base / 'drivers' / 'Adreno740').is_dir() and (base / 'unixnu').is_file():
            return base
    sibling = DEVICE.parent / 'UniXNU'
    if sibling.is_dir():
        return sibling
    return start

ROOT = Path(os.environ.get('UNIXNU_TREE') or Path.cwd())
UNIXNU_ROOT = _find_unixnu_root(ROOT)
if os.environ.get('UNIXNU_DEVICE'):
    DEVICE = Path(os.environ['UNIXNU_DEVICE'])
elif (UNIXNU_ROOT.parent / 'perseus-ios16-port').is_dir():
    DEVICE = UNIXNU_ROOT.parent / 'perseus-ios16-port'
elif (UNIXNU_ROOT.parent / 'UniXNU-perseus').is_dir():
    DEVICE = UNIXNU_ROOT.parent / 'UniXNU-perseus'
else:
    DEVICE = Path(__file__).resolve().parents[1]
MACHINE = os.environ.get('XNU_MACHINE_CONFIG') or 'BCM2837'
OUT = ROOT / 'build/sheng-platform-power'
OUT.mkdir(parents=True, exist_ok=True)
archive = OUT / 'libShengPlatformPower.a'
recipe = ROOT / f'build/xnu/ios-obj/DEVELOPMENT_ARM64_{MACHINE}/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
record = json.loads(recipe.read_text().strip().rstrip(','))

sys.path.insert(0, str(UNIXNU_ROOT / 'kits/XnuPrelink'))
from native_prelink import macho, backed_offset

# 1. Prepare deferred IOBlockStorageDevice.cpp
base_src = ROOT / 'refer/IOStorageFamily/IOBlockStorageDevice.cpp'
base_out = OUT / 'IOBlockStorageDevice.cpp'
orig = base_src.read_text()
macro = 'OSDefineMetaClassAndAbstractStructors(IOBlockStorageDevice,IOService)'
assert macro in orig, 'IOBlockStorageDevice macro not found'
replacement = '''extern "C" const OSMetaClass *native_source_storage_parent(void);
OSDefineMetaClassWithInit(IOBlockStorageDevice, IOService, )
IOBlockStorageDevice::MetaClass::MetaClass()
    : OSMetaClass("UniXNUBlockStorageDevice", native_source_storage_parent(), sizeof(IOBlockStorageDevice)) {}
OSDefineAbstractStructors(IOBlockStorageDevice, IOService)
OSDefineOperatorMethods(IOBlockStorageDevice)'''
base_out.write_text(orig.replace(macro, replacement, 1))

# 2. Generate OriginalLegacyFramebufferABI.h for Apple iOS 16.7.16 (20H392) IOMobileFramebufferLegacy
# Verified directly from 20H392 kernelcache.decompressed:
#   sizeof = 0x1660, 338 vtable slots, 9 pure slots = [211, 212, 242, 243, 292, 293, 321, 322, 329]
#   width=+5208, height=+5212, current=+4872, pending_head=+4880, pending_tail=+4888, vsync_clients=+4992
#   request: surfaces=+2184, next=+2408, prev=+2416
PURE_20H392 = {211, 212, 242, 243, 292, 293, 321, 322, 329}
SLIDE = -0x1000000

abi_hdr = '''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated ABI header for Apple iOS 16.7.16 (20H392) IOMobileFramebufferLegacy (338 slots, 0x1660 bytes)
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];};
static constexpr unsigned kLegacyVsyncClients=4992;
static constexpr unsigned kRequestRect0=17,kRequestRect1=81,kRequestMasks=792,kRequestOptions=804,kRequestDims=816,kRequestSurfaces=2184;
#define NATIVE_LEGACY_LEAVES(LEAF) LEAF(211) LEAF(242) LEAF(243) LEAF(292) LEAF(293) LEAF(322) LEAF(329)
class IOMobileFramebufferLegacy : public IOService {
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[0x1660-sizeof(IOService)];
public:
 void installBootDimensions(uint32_t width,uint32_t height) {
  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+5208)=width;
  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+5212)=height;
 }
 const OriginalLegacySwapRequest *pendingSwapRequest() const {
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+4880,sizeof(request));return request;
 }
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {
  const OriginalLegacySwapRequest *next=nullptr;
  if(request)memcpy(&next,reinterpret_cast<const unsigned char *>(request)+2408,sizeof(next));
  return next;
 }
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+4872,8);memcpy(&head,self+4880,8);memcpy(&tail,self+4888,8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+2408,8);memcpy(&previous,bytes+2416,8);
  if(previous!=self+4880)return false;
  if(next) {
   const void *link=self+4880;
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+2416,&link,8);
  } else if(tail!=bytes+2408)return false;
  memcpy(self+4872,&request,8);
  if(next) {memcpy(self+4880,&next,8);}
  else {const void *empty=nullptr,*emptyTail=self+4880;memcpy(self+4880,&empty,8);memcpy(self+4888,&emptyTail,8);}
  return true;
 }
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
for i in range(168, 338):
    if i == 184: abi_hdr += ' virtual bool isMainDisplay();\n'
    elif i == 188: abi_hdr += ' virtual IOReturn getDotPitch(uint32_t *);\n'
    elif i == 212: abi_hdr += ' virtual IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0;\n'
    elif i == 246: abi_hdr += ' virtual void getDisplayDimensions(uint32_t *,uint32_t *);\n'
    elif i == 274: abi_hdr += ' virtual bool startHardware();\n'
    elif i == 276: abi_hdr += ' virtual void kickSwapQueue();\n'
    elif i == 281: abi_hdr += ' virtual void completeCurrentSwap();\n'
    elif i == 282: abi_hdr += ' virtual bool validateSwap(const OriginalLegacySwapRequest *);\n'
    elif i == 287: abi_hdr += ' virtual bool getRefreshAttributes(uint64_t *,bool);\n'
    elif i == 321: abi_hdr += ' virtual IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0;\n'
    elif i == 336: abi_hdr += ' virtual int applyStateRequest(OriginalLegacyStateRequest *,bool);\n'
    elif i in PURE_20H392: abi_hdr += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
    else: abi_hdr += f' virtual void opaque{i}();\n'
abi_hdr += '};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)==0x1660,"20H392 IOMobileFramebufferLegacy size");\n'
(OUT / 'OriginalLegacyFramebufferABI.h').write_text(abi_hdr)

# 2b. Generate OriginalHidDeviceABI.h for Apple iOS 16.7.16 (20H392) IOHIDDevice (207 slots, 0xd0 bytes)
# Verified directly from 20H392 kernelcache.decompressed:
#   sizeof = 0xd0, 207 vtable slots, pure = [180], vptr = 0xfffffff006cbe2d0
hid_hdr = '''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated ABI header for Apple iOS 16.7.16 (20H392) IOHIDDevice (207 slots, 0xd0 bytes)
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
class IOHIDDevice : public IOService {
 OSDeclareAbstractStructors(IOHIDDevice)
 unsigned char originalPrivate[0xd0 - sizeof(IOService)];
public:
 using IOService::setProperty;
 IOReturn Dispatch(IORPC) override;
 void free() override;
 bool init(OSDictionary *properties = nullptr) override;
 bool setProperty(const OSSymbol *, OSObject *) override;
 bool willTerminate(IOService *, IOOptionBits) override;
 IOReturn configureReport(IOReportChannelList *, IOReportConfigureAction, void *, void *) override;
 IOReturn updateReport(IOReportChannelList *, IOReportUpdateAction, void *, void *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 bool handleOpen(IOService *, IOOptionBits, void *) override;
 void handleClose(IOService *, IOOptionBits) override;
 bool handleIsOpen(const IOService *) const override;
 bool matchPropertyTable(OSDictionary *, SInt32 *) override;
 IOReturn message(UInt32, IOService *, void *) override;
 IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;
'''
for i in range(168, 207):
    if i == 171: hid_hdr += ' virtual OSString *newTransportString() const;\n'
    elif i == 173: hid_hdr += ' virtual OSString *newProductString() const;\n'
    elif i == 180: hid_hdr += ' virtual IOReturn newReportDescriptor(IOMemoryDescriptor **) const = 0;\n'
    elif i == 181: hid_hdr += ' virtual IOReturn handleReport(IOMemoryDescriptor *, unsigned, IOOptionBits);\n'
    else: hid_hdr += f' virtual void opaque{i}();\n'
hid_hdr += '};\nstatic_assert(sizeof(IOHIDDevice) == 0xd0, "20H392 IOHIDDevice size");\n'
(OUT / 'OriginalHidDeviceABI.h').write_text(hid_hdr)

def compile_cpp(source: Path, obj: Path, extra_inc=None):
    cmd, i = [], 0
    args = record['arguments']
    while i < len(args):
        a = args[i]
        if a == record['file']:
            cmd.append(str(source))
        elif a == '-o':
            cmd += ['-o', str(obj)]
            i += 1
        elif a == '-MJ':
            i += 1
        elif a == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        elif not a.startswith('-W'):
            cmd.append(a)
        i += 1
    if extra_inc:
        cmd.extend(extra_inc)
    cmd.append('-Wno-everything')
    subprocess.check_call(cmd, cwd=record['directory'])

def compile_c(source: Path, obj: Path, extra_inc=None):
    c_recipe = ROOT / f'build/xnu/ios-obj/DEVELOPMENT_ARM64_{MACHINE}/osfmk/DEVELOPMENT/machine_task.o.json'
    c_rec = json.loads(c_recipe.read_text().strip().rstrip(','))
    cmd, i = [], 0
    args = c_rec['arguments']
    while i < len(args):
        a = args[i]
        if a == c_rec['file']:
            cmd.append(str(source))
        elif a == '-o':
            cmd += ['-o', str(obj)]
            i += 1
        elif a == '-MJ':
            i += 1
        elif a == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        elif not a.startswith('-W'):
            cmd.append(a)
        i += 1
    if extra_inc:
        cmd.extend(extra_inc)
    cmd.append('-Wno-everything')
    subprocess.check_call(cmd, cwd=c_rec['directory'])

def assemble_s(source: Path, obj: Path):
    clang = record['arguments'][0]
    subprocess.check_call([clang, '--target=arm64-apple-ios16.7.0', '-c', str(source), '-o', str(obj)], cwd=record['directory'])

def defer_macho_init(src_o: Path, dst_o: Path, sym_name: str):
    data = bytearray(src_o.read_bytes())
    magic, _, _, _, ncmds, _, _, _ = struct.unpack_from('<8I', data, 0)
    assert magic == 0xfeedfacf
    off = 32
    found_sec = False
    found_sym = False
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from('<2I', data, off)
        if cmd == 0x19: # LC_SEGMENT_64
            nsects = struct.unpack_from('<I', data, off + 64)[0]
            soff = off + 72
            for _ in range(nsects):
                sectname = data[soff:soff+16].split(b'\0', 1)[0]
                if sectname == b'__mod_init_func':
                    data[soff:soff+16] = b'__mod_init_skip\0'
                    flags = struct.unpack_from('<I', data, soff + 64)[0]
                    struct.pack_into('<I', data, soff + 64, flags & ~0xff)
                    found_sec = True
                soff += 80
        elif cmd == 0x02: # LC_SYMTAB
            symoff, nsyms, stroff, _ = struct.unpack_from('<4I', data, off + 8)
            target_b = sym_name.encode() + b'\0'
            for s in range(nsyms):
                eoff = symoff + s * 16
                strx, n_type, n_sect, n_desc, n_val = struct.unpack_from('<IBBHQ', data, eoff)
                end = data.find(b'\0', stroff + strx)
                name = bytes(data[stroff + strx:end + 1])
                if name == target_b:
                    data[eoff + 4] = n_type | 0x01 # N_EXT
                    found_sym = True
        off += cmdsize
    assert found_sec, f'__mod_init_func not found in {src_o}'
    assert found_sym, f'{sym_name} not found in {src_o}'
    dst_o.write_bytes(data)

storage_inc = ['-I', str(ROOT / 'build/storage-abi/include'), '-I', str(ROOT / '.cache/xnu-work/osfmk')]
gop_dir = UNIXNU_ROOT / 'drivers/GopFramebuffer'
gop_inc = ['-I', str(OUT), '-I', str(gop_dir), '-I', str(ROOT / '.cache/xnu-work/osfmk')]

pmgr_o = OUT / 'PerseusPMGR.o'
base_o = OUT / 'IOBlockStorageDevice.o'
base_late_o = OUT / 'IOBlockStorageDevice.late.o'
ufs_o = OUT / 'PerseusUfs.o'
ufs_late_o = OUT / 'PerseusUfs.late.o'
aks_o = OUT / 'NativeKeyStoreEvents.o'
aks_late_o = OUT / 'NativeKeyStoreEvents.late.o'
gop_bridge_o = OUT / 'PerseusGopDisplay.o'
thread_diag_o = OUT / 'PerseusThreadDiag.o'
nld_o = OUT / 'NativeLegacyDisplay.o'
nld_late_o = OUT / 'NativeLegacyDisplay.late.o'
ngp_o = OUT / 'NativeGOPPresenter.o'
ngp_late_o = OUT / 'NativeGOPPresenter.late.o'
acc_o = OUT / 'NativeOfflineAccelerator.o'
acc_late_o = OUT / 'NativeOfflineAccelerator.late.o'
aes_o = OUT / 'NativeAES.o'
aes_late_o = OUT / 'NativeAES.late.o'
touch_hid_o = OUT / 'PerseusTouchHID.o'
touch_hid_late_o = OUT / 'PerseusTouchHID.late.o'
touch_o = OUT / 'PerseusTouch.o'
buttons_o = OUT / 'PerseusButtons.o'
battery_o = OUT / 'PerseusBattery.o'
battery_late_o = OUT / 'PerseusBattery.late.o'
adreno_o = OUT / 'PerseusAdreno630.o'
adreno_client_o = OUT / 'PerseusAdrenoClient.o'
adreno_client_late_o = OUT / 'PerseusAdrenoClient.late.o'
bind_o = OUT / 'original-bindings.o'

aks_src = UNIXNU_ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp'

compile_cpp(DEVICE / 'package/PerseusPMGR.cpp', pmgr_o)
compile_cpp(base_out, base_o, storage_inc)
compile_cpp(DEVICE / 'package/PerseusUfs.cpp', ufs_o, storage_inc)
compile_cpp(aks_src, aks_o)
compile_cpp(DEVICE / 'package/PerseusGopDisplay.cpp', gop_bridge_o, gop_inc)
compile_c(DEVICE / 'package/PerseusThreadDiag.c', thread_diag_o)
compile_cpp(gop_dir / 'NativeLegacyDisplay.cpp', nld_o, gop_inc)
compile_cpp(gop_dir / 'NativeGOPPresenter.cpp', ngp_o, gop_inc)
compile_cpp(UNIXNU_ROOT / 'drivers/AdrenoMetal/NativeOfflineAccelerator.cpp', acc_o, ['-I', str(UNIXNU_ROOT / 'drivers/AdrenoMetal')])
compile_cpp(UNIXNU_ROOT / 'drivers/SoftwareAES/NativeAES.cpp', aes_o, ['-I', str(UNIXNU_ROOT / 'drivers/SoftwareAES'), '-I', str(ROOT / '.cache/xnu-work/bsd')])
subprocess.check_call(['python3', str(DEVICE / 'scripts/gen-a630-fw-header.py'), str(OUT / 'PerseusA630Fw.h')])
compile_cpp(DEVICE / 'package/PerseusTouchHID.cpp', touch_hid_o, ['-I', str(OUT), '-I', str(ROOT / '.cache/xnu-work/iokit'), '-I', str(ROOT / '.cache/xnu-work/osfmk')])
compile_cpp(DEVICE / 'package/PerseusTouch.cpp', touch_o, ['-I', str(OUT), '-I', str(ROOT / '.cache/xnu-work/osfmk')])
compile_cpp(DEVICE / 'package/PerseusButtons.cpp', buttons_o, ['-I', str(OUT), '-I', str(ROOT / '.cache/xnu-work/osfmk')])
compile_cpp(DEVICE / 'package/PerseusBattery.cpp', battery_o, ['-I', str(OUT), '-I', str(DEVICE / 'package'), '-I', str(ROOT / '.cache/xnu-work/iokit'), '-I', str(ROOT / '.cache/xnu-work/osfmk')])
adreno_inc = ['-I', str(OUT), '-I', str(UNIXNU_ROOT / 'drivers/Adreno740'), '-I', str(ROOT / '.cache/xnu-work/iokit'), '-I', str(ROOT / '.cache/xnu-work/osfmk')]
compile_cpp(DEVICE / 'package/PerseusAdreno630.cpp', adreno_o, adreno_inc)
compile_cpp(DEVICE / 'package/PerseusAdrenoClient.cpp', adreno_client_o, adreno_inc)

# 3. Extract IOMobileFramebufferLegacy inherited vtable relocations from NativeLegacyDisplay.o and bind to 20H392 post-slide VAs
kc_path = Path(os.environ.get('UNIXNU_KERNELCACHE') or (UNIXNU_ROOT / 'out/ipsw/20H392/kernelcache.decompressed'))
kc = kc_path.read_bytes()
kc_info = macho(kc)
legacy_vptr = 0xfffffff006def8e0
voff = backed_offset(kc_info['segments'], legacy_vptr, 338 * 8, len(kc))
legacy_slots = struct.unpack_from('<338Q', kc, voff)

raw = nld_o.read_bytes()
nld_info = macho(raw)
st = next(p for c, p, _ in nld_info['commands'] if c == 2)
sy, count, str_off, _ = struct.unpack_from('<4I', raw, st + 8)
symbols = []
for idx in range(count):
    ix, kind, section, _, va = struct.unpack_from('<IBBHQ', raw, sy + idx * 16)
    symbols.append((raw[str_off + ix:raw.index(b'\0', str_off + ix)].decode(), va, kind))

vtable_va = next(va for name, va, _ in symbols if name == '__ZTV19NativeLegacyDisplay')
relocs = {}
for seg in nld_info['segments']:
    for sec in seg['sections']:
        if sec['va'] <= vtable_va < sec['va'] + sec['size']:
            ro, rc = struct.unpack_from('<2I', raw, sec['command_offset'] + 56)
            for r in range(rc):
                offset, bits = struct.unpack_from('<2I', raw, ro + r * 8)
                if (bits >> 27) & 1 and (bits >> 28) == 0 and ((bits >> 25) & 3) == 3:
                    relocs[sec['va'] + offset] = symbols[bits & 0xffffff][0]

bindings = {
    '__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass': 0xfffffff005c0bbbc + SLIDE,
    '__ZN25IOMobileFramebufferLegacyD2Ev': 0xfffffff005c0bc08 + SLIDE,
    '__ZN25IOMobileFramebufferLegacy10gMetaClassE': 0xfffffff007a45540 + SLIDE,
    '__ZTV25IOMobileFramebufferLegacy': (legacy_vptr - 16) + SLIDE,
    '_native_legacy_vsync_notify': 0xfffffff005c1b838 + SLIDE,
    '_native_legacy_set_refresh_properties': 0xfffffff005c23610 + SLIDE,
    '_native_legacy_surface_descriptor': 0xfffffff005a4e724 + SLIDE,
    '_native_legacy_surface_width': 0xfffffff005a4e7f4 + SLIDE,
    '_native_legacy_surface_height': 0xfffffff005a4e7fc + SLIDE,
    '_native_legacy_surface_stride': 0xfffffff005a4e80c + SLIDE,
    '_native_legacy_surface_format': 0xfffffff005a4e7e4 + SLIDE,
    '_native_legacy_surface_allocation': 0xfffffff005a4e834 + SLIDE,
    '_native_legacy_surface_planes': 0xfffffff005a4e82c + SLIDE,
    '__ZN15IOAcceleratorESC2EPK11OSMetaClass': 0xfffffff006b45248 + SLIDE,
    '__ZN15IOAcceleratorESD2Ev': 0xfffffff006b45268 + SLIDE,
    '__ZN15IOAcceleratorES10gMetaClassE': 0xfffffff007bb6448 + SLIDE,
    '__ZTV15IOAcceleratorES': 0xfffffff006fc9e68 + SLIDE,
    '__ZN16IOAESAcceleratorC2EPK11OSMetaClass': 0xfffffff0056d9058 + SLIDE,
    '__ZN16IOAESAcceleratorD2Ev': 0xfffffff0056d907c + SLIDE,
    '__ZN16IOAESAccelerator10gMetaClassE': 0xfffffff007a11050 + SLIDE,
    '__ZTV16IOAESAccelerator': 0xfffffff006ca89f8 + SLIDE,
}

for slot in range(338):
    sym = relocs.get(vtable_va + 16 + slot * 8)
    assert sym, f'Missing vtable relocation at slot {slot}'
    if '25IOMobileFramebufferLegacy' in sym:
        assert slot not in PURE_20H392, f'Pure slot {slot} still points to base'
        bindings[sym] = legacy_slots[slot] + SLIDE

# Also check if NativeLegacyDisplay.o calls any other IOMobileFramebufferLegacy:: method directly (e.g. init/start/completeCurrentSwap/getDisplayDimensions)
undef = {n for n, _, k in symbols if k == 1 and '25IOMobileFramebufferLegacy' in n}
# Map known direct calls if not already in vtable relocs (e.g. overridden methods called via IOMobileFramebufferLegacy::foo())
direct_slot_map = {
    '__ZN25IOMobileFramebufferLegacy4freeEv': 14,
    '__ZN25IOMobileFramebufferLegacy4initEP12OSDictionary': 21,
    '__ZN25IOMobileFramebufferLegacy13setPropertiesEP8OSObject': 44,
    '__ZN25IOMobileFramebufferLegacy18systemWillShutdownEj': 79,
    '__ZN25IOMobileFramebufferLegacy5probeEP9IOServicePi': 85,
    '__ZN25IOMobileFramebufferLegacy5startEP9IOService': 86,
    '__ZN25IOMobileFramebufferLegacy4stopEP9IOService': 87,
    '__ZNK25IOMobileFramebufferLegacy11getWorkLoopEv': 111,
    '__ZN25IOMobileFramebufferLegacy13newUserClientEP4taskPvjPP12IOUserClient': 141,
    '__ZN25IOMobileFramebufferLegacy13setPowerStateEmP9IOService': 155,
    '__ZN25IOMobileFramebufferLegacy13isMainDisplayEv': 184,
    '__ZN25IOMobileFramebufferLegacy11getDotPitchEPj': 188,
    '__ZN25IOMobileFramebufferLegacy20getDisplayDimensionsEPjS0_': 246,
    '__ZN25IOMobileFramebufferLegacy13startHardwareEv': 274,
    '__ZN25IOMobileFramebufferLegacy13kickSwapQueueEv': 276,
    '__ZN25IOMobileFramebufferLegacy19completeCurrentSwapEv': 281,
    '__ZN25IOMobileFramebufferLegacy12validateSwapEPK25OriginalLegacySwapRequest': 282,
    '__ZN25IOMobileFramebufferLegacy20getRefreshAttributesEPyb': 287,
    '__ZN25IOMobileFramebufferLegacy17applyStateRequestEP26OriginalLegacyStateRequestb': 336,
}
for u in undef:
    if u not in bindings:
        assert u in direct_slot_map, f'Unmapped IOMobileFramebufferLegacy symbol: {u}'
        bindings[u] = legacy_slots[direct_slot_map[u]] + SLIDE


aes_vptr = 0xfffffff006ca8a08
aes_voff = backed_offset(kc_info['segments'], aes_vptr, 181 * 8, len(kc))
aes_slots = struct.unpack_from('<181Q', kc, aes_voff)
aes_raw = aes_o.read_bytes()
aes_info = macho(aes_raw)
aes_st = next(p for c, p, _ in aes_info['commands'] if c == 2)
asy, acount, astr_off, _ = struct.unpack_from('<4I', aes_raw, aes_st + 8)
aes_syms = [(aes_raw[astr_off + struct.unpack_from('<IBBHQ', aes_raw, asy + i*16)[0]:aes_raw.index(b'\0', astr_off + struct.unpack_from('<IBBHQ', aes_raw, asy + i*16)[0])].decode(),
             struct.unpack_from('<IBBHQ', aes_raw, asy + i*16)[4],
             struct.unpack_from('<IBBHQ', aes_raw, asy + i*16)[1]) for i in range(acount)]
aes_vt_va = next(va for n, va, _ in aes_syms if n == '__ZTV9NativeAES')
for seg in aes_info['segments']:
    for sec in seg['sections']:
        if sec['va'] <= aes_vt_va < sec['va'] + sec['size']:
            ro, rc = struct.unpack_from('<2I', aes_raw, sec['command_offset'] + 56)
            for r in range(rc):
                offset, bits = struct.unpack_from('<2I', aes_raw, ro + r * 8)
                if (bits >> 27) & 1 and (bits >> 28) == 0 and ((bits >> 25) & 3) == 3:
                    slot = (sec['va'] + offset - (aes_vt_va + 16)) // 8
                    sym = aes_syms[bits & 0xffffff][0]
                    if '16IOAESAccelerator' in sym and 0 <= slot < 181:
                        bindings[sym] = aes_slots[slot] + SLIDE
for sym, _, kind in aes_syms:
    if kind == 1 and '16IOAESAccelerator' in sym and sym not in bindings:
        if '5startEP9IOService' in sym: bindings[sym] = aes_slots[86] + SLIDE
        elif '11getWorkLoopEv' in sym: bindings[sym] = aes_slots[111] + SLIDE
        elif '20callPlatformFunction' in sym: bindings[sym] = aes_slots[137] + SLIDE

hid_vptr = 0xfffffff006cbe2d0
hid_voff = backed_offset(kc_info['segments'], hid_vptr, 207 * 8, len(kc))
hid_slots = struct.unpack_from('<207Q', kc, hid_voff)
bindings['__ZN11IOHIDDeviceC2EPK11OSMetaClass'] = 0xfffffff005726b9c + SLIDE
bindings['__ZN11IOHIDDeviceD2Ev'] = 0xfffffff005726bbc + SLIDE
bindings['__ZN11IOHIDDevice10gMetaClassE'] = 0xfffffff007a128e0 + SLIDE
bindings['__ZTV11IOHIDDevice'] = (hid_vptr - 16) + SLIDE

hid_raw = touch_hid_o.read_bytes()
hid_info = macho(hid_raw)
hid_st = next(p for c, p, _ in hid_info['commands'] if c == 2)
hsy, hcount, hstr_off, _ = struct.unpack_from('<4I', hid_raw, hid_st + 8)
hid_syms = [(hid_raw[hstr_off + struct.unpack_from('<IBBHQ', hid_raw, hsy + i*16)[0]:hid_raw.index(b'\0', hstr_off + struct.unpack_from('<IBBHQ', hid_raw, hsy + i*16)[0])].decode(),
             struct.unpack_from('<IBBHQ', hid_raw, hsy + i*16)[4],
             struct.unpack_from('<IBBHQ', hid_raw, hsy + i*16)[1]) for i in range(hcount)]
hid_vt_va = next(va for n, va, _ in hid_syms if n == '__ZTV15PerseusTouchHID')
hid_relocs = {}
for seg in hid_info['segments']:
    for sec in seg['sections']:
        if sec['va'] <= hid_vt_va < sec['va'] + sec['size']:
            ro, rc = struct.unpack_from('<2I', hid_raw, sec['command_offset'] + 56)
            for r in range(rc):
                offset, bits = struct.unpack_from('<2I', hid_raw, ro + r * 8)
                if (bits >> 27) & 1 and (bits >> 28) == 0 and ((bits >> 25) & 3) == 3:
                    hid_relocs[sec['va'] + offset] = hid_syms[bits & 0xffffff][0]
for slot in range(207):
    sym = hid_relocs.get(hid_vt_va + 16 + slot * 8)
    assert sym, f'Missing PerseusTouchHID vtable relocation at slot {slot}'
    if '11IOHIDDevice' in sym:
        assert slot != 180, 'Pure slot 180 still points to IOHIDDevice'
        bindings[sym] = hid_slots[slot] + SLIDE
hid_direct = {
    '__ZN11IOHIDDevice4freeEv': 14,
    '__ZN11IOHIDDevice4initEP12OSDictionary': 21,
    '__ZN11IOHIDDevice5startEP9IOService': 86,
    '__ZN11IOHIDDevice4stopEP9IOService': 87,
    '__ZN11IOHIDDevice12handleReportEP18IOMemoryDescriptorjj': 181,
}
for sym, _, kind in hid_syms:
    if kind == 1 and '11IOHIDDevice' in sym and sym not in bindings:
        assert sym in hid_direct, f'Unmapped IOHIDDevice symbol: {sym}'
        bindings[sym] = hid_slots[hid_direct[sym]] + SLIDE

asm_path = OUT / 'original-bindings.S'
asm_path.write_text(''.join(f'.globl {name}\n.set {name}, {va:#x}\n' for name, va in sorted(bindings.items())))
assemble_s(asm_path, bind_o)

defer_macho_init(base_o, base_late_o, '__GLOBAL__sub_I_IOBlockStorageDevice.cpp')
defer_macho_init(ufs_o, ufs_late_o, '__GLOBAL__sub_I_PerseusUfs.cpp')
defer_macho_init(aks_o, aks_late_o, '__GLOBAL__sub_I_NativeKeyStoreEvents.cpp')
defer_macho_init(nld_o, nld_late_o, '__GLOBAL__sub_I_NativeLegacyDisplay.cpp')
defer_macho_init(ngp_o, ngp_late_o, '__GLOBAL__sub_I_NativeGOPPresenter.cpp')
defer_macho_init(acc_o, acc_late_o, '__GLOBAL__sub_I_NativeOfflineAccelerator.cpp')
defer_macho_init(aes_o, aes_late_o, '__GLOBAL__sub_I_NativeAES.cpp')
defer_macho_init(touch_hid_o, touch_hid_late_o, '__GLOBAL__sub_I_PerseusTouchHID.cpp')
defer_macho_init(adreno_client_o, adreno_client_late_o, '__GLOBAL__sub_I_PerseusAdrenoClient.cpp')
defer_macho_init(battery_o, battery_late_o, '__GLOBAL__sub_I_PerseusBattery.cpp')

archive.unlink(missing_ok=True)
subprocess.check_call([
    'llvm-ar', 'rcs', str(archive),
    str(pmgr_o), str(base_late_o), str(ufs_late_o), str(aks_late_o),
    str(gop_bridge_o), str(thread_diag_o), str(nld_late_o), str(ngp_late_o), str(acc_late_o), str(aes_late_o), str(touch_hid_late_o), str(touch_o), str(buttons_o), str(battery_late_o), str(adreno_o), str(adreno_client_late_o), str(bind_o),
])
print(f'Built {archive} (100% Pure UniXNU: PMGR + PerseusUfs + AppleKeyStoreState + GopFramebuffer 20H392, {len(bindings)} bindings)')
