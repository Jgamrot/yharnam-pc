# Bloodborne port - next steps if a crash happens without enough info

Context (Dec 18 2026): the device-lost crashes are being chased with GPU checkpoints
(BB_GPU_CHECKPOINTS=1), a self-written process dump on device lost, and a semaphore
wait watchdog.

**Done Dec 19 2026:** both items below are implemented. The trace goes to
`gpu-checkpoints.log` (rotated at 32 MiB, one old file kept) in `BB_CRASH_DUMP_DIR`, flushed
every 2 s (`BB_GPU_CHECKPOINTS_FLUSH=0` off, `BB_GPU_CHECKPOINTS_FLUSH_MS` period). Each draw
and dispatch now also records `guest draw/dispatch #N at 0x...` with the guest address it
reads (index buffer, compute program, indirect args), so the trace reads as a game-side
sequence. Still open from the list below that were not done: the PM4 packet address as a
label (needs plumbing through the draw pipe).

If a crash still leaves us without a clear culprit, add these:

1. **Periodic checkpoint flush (highest value)**
   The port keeps a ring buffer of the last ~130k GPU commands in memory only. Add a
   background flush every few seconds that appends the last N checkpoints to a file on
   disk, so a hard freeze, kill or reset still leaves the trail. Needs no dump and no
   debugger.

2. **Command-source labels**
   Tag each checkpoint with the guest-side draw/dispatch that produced it, so the
   flushed log reads as a game-side trace instead of shader hashes.

Both are changes in the port source at C:\Dev\yharnam-pc (MSYS2 CLANG64 toolchain is
installed; build with: bash.exe -lc "export MSYS2_ROOT=/c/Users/Apple/msys64; cd /c/Dev/yharnam-pc && ./build.sh").

## Later: controller handling

- Camera spun with two pads connected at once (real DualSense read natively + DS4Windows'
  virtual Xbox 360 pad). Newer upstream versions follow the controller that is actually used
  (BB_PAD_FOLLOW); this fork should get the same logic so a virtual pad cannot double-drive
  the camera. Workaround until then: close DS4Windows (the game reads the DualSense itself).
