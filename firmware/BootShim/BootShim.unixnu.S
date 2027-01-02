/*
 * BootShim used by `unixnu bootimg` (Format 2 fastboot-boot image).
 *
 * Derived from Project-Silicium/Mu-Silicium BootShim/BootShim.S. The only
 * functional change is the ARM64 Image Size field: it reports the shim plus
 * the appended firmware volume (FD_SIZE + (_Payload - _Head)), which is what
 * bootimg.compile_shim requires for the shim + FD header.
 *
 * The stock baldur BootShim in this directory keeps text_offset = 0 for the
 * stock boot_a repack scripts and is copied to baldurPkg/BootShim; this file
 * is synced to the Mu-Silicium checkout's top-level BootShim/BootShim.S,
 * which unixnu bootimg compiles.
 */
_Head:
  adr   x1, _Payload
  b     _Start

#if REQUIRES_KERNEL_HEADER == 1
_StackBase:
  .quad FD_BASE

_StackSize:
  .quad FD_SIZE + (_Payload - _Head)
  .quad 0
  .quad 0
  .quad 0
  .quad 0
  .ascii "ARM\x64"
  .long 0
#endif

_Start:
  mov   x4, x1
  ldr   x5, =FD_BASE
  cmp   x4, x5
  beq   _Entry
  ldr   x6,  =FD_SIZE

_CopyLoop:
  ldp   x2, x3, [x4], #16
  stp   x2, x3, [x5], #16
  subs  x6, x6, #16
  b.ne  _CopyLoop
  ldr   x5, =FD_BASE

_Entry:
  br    x5

_Dead:
  b     _Dead

.text
.align 4

_Payload:
