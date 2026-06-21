# Troubleshooting / crash recovery

## Critical: logs live in RAM and are LOST on a hard crash unless flushed

`/var/log` on this device is RAM-backed (`orangepi-ramlog`, on top of
`zram1`) — it only gets synced to the persistent copy on disk
(`/var/log.hdd/`) on clean shutdown, or when explicitly told to. **A hard
crash skips that sync entirely**, so anything logged since the last sync
— including a SysRq backtrace you just triggered — is gone forever the
moment the RAM gets wiped on reboot. This is exactly what happened on the
second hang: SysRq may well have worked, but there is no way to tell,
because whatever it logged never made it to disk before the reboot.

**Flush logs to disk on demand** (do this as step 2.5 below, immediately
after any SysRq dump and before rebooting):

```bash
sudo systemctl reload orangepi-ramlog.service
```

Confirm it worked: `ls -la /var/log.hdd/kern.log` should show the same
size/timestamp as `/var/log/kern.log`.

## What happened once already

During PIP-compositor development, two RGA call paths (`imfill()`, and a
`malloc()`'d buffer via `wrapbuffer_virtualaddr_t`) triggered real
kernel-level driver errors:

```
rga_mm: failed to map buffer
rga_mm: RGA_MMU unsupported memory larger than 4G!
rga_mm: scheduler core[4] unsupported mm_flag[0x0]!
rga_job: job_commit failed
```

Combined with repeatedly `kill -9`-ing the test process while RGA jobs may
have been in flight (no graceful shutdown, no draining), this eventually
wedged the kernel's RGA/dma-buf scheduler state badly enough to hang the
whole machine — fan spun up to max, display/console froze, no clean
shutdown in the logs (`journalctl --boot=-1` just stops dead, no
"Reached target shutdown"). Required a hard power-cycle.

Both problematic call paths were replaced with a plain DRM-dumb-buffer +
fd-based `wrapbuffer_fd_t()` approach (see `pip_compositor.cpp` / commit
`57f6141`), which has not reproduced the issue. But the same class of risk
applies to *any* new RGA call path being tried for the first time — treat
unfamiliar RGA usage, especially anything other than the already-proven
`improcess()` + `wrapbuffer_fd_t()` pattern, as a real-hang risk until
proven otherwise on this hardware.

## Second incident (2026-06-21, same day) — ROOT CAUSE CONFIRMED

System hung again shortly after building an async/fenced-RGA variant of
the compositor — `improcess()` called with `IM_ASYNC` plus
`acquire_fence_fd`/`release_fence_fd` chaining across the 4 blits per
tick (clear + main + 2 PIPs), instead of the default synchronous/blocking
call used everywhere else in this codebase.

The crash itself predates the RAM-log flush fix (above), so nothing
useful was recoverable from this machine's own logs after the fact —
**but a separate, already-open SSH session on another terminal received
the live `wall`/syslog broadcast at the moment of the crash**, which
captured the actual kernel BUG report:

```
kernel: BUG: spinlock recursion on CPU#0, irq/36-rga3_cor/233
kernel: lock: 0xffffff810639f288, .magic: dead4ead, .owner: irq/36-rga3_cor/233, .owner_cpu: 0
```

This is a **confirmed kernel-driver bug**, not a guess: a spinlock
recursion in the RGA3 core's IRQ-completion handler (`rga3_cor`). This is
exactly the code path `IM_ASYNC` exercises — job completion delivered via
a hardware interrupt — that the synchronous call never touches (it just
blocks inside the ioctl; no separate completion-IRQ race involved the
same way). **`IM_ASYNC` RGA submission is unsafe on this device's current
kernel/RGA3 driver and must not be used** until/unless that driver bug is
fixed upstream. This is not fixable from userspace/our code.

Lesson for next time: if a hang happens with multiple terminals/SSH
sessions open, **check all of them** — a `wall` broadcast like this one
can survive even when the box that triggered it doesn't, since it landed
on a separate (still-alive) session before the crash took down the
machine sending it.

Status: the async/fenced implementation is preserved on branch
`RGA-async` (commit `0ab75c6`) for reference, but should **not be run
again** on this hardware — the bug is in the kernel, not the code, so
re-running it would just reproduce the same crash. `PIP` (this branch)
stays on the proven synchronous implementation.

## Setting up recovery in advance (do this once)

`sysrq` is disabled by default on this image. Enable it so there's a way
to recover (or at least get a diagnostic dump) without pulling power, even
if the system looks fully frozen:

```bash
sudo sysctl -w kernel.sysrq=1
echo "kernel.sysrq = 1" | sudo tee /etc/sysctl.d/99-sysrq.conf   # persists across reboots
```

## If it hangs again — escalate in this order

1. **Try SSH in from another device**, but don't count on it — during the
   actual incident this happened, SSH was *not* responding either (the
   hang took the network stack/sshd down with it, not just the
   display/console). Worth a quick attempt since it's non-destructive and
   fast to rule out, but go straight to step 2 if it doesn't connect
   immediately rather than waiting on it.

2. **Magic SysRq via physical keyboard** (once enabled above) — `Alt + SysRq + <letter>`
   on a USB keyboard plugged directly into the device. This is the one that
   matters most: it needs no working shell, SSH, or X session at all — the
   kernel handles the key combo directly at the keyboard-interrupt level,
   so it can work even in exactly the scenario that happened last time
   (SSH down too), as long as the kernel hasn't fully deadlocked (just
   hung in a driver). `SysRq` is usually shared with `Print Screen`
   (sometimes needs `Fn` too on compact keyboards — **confirmed working on
   this setup**: hold `Alt`, then hold `Fn+PrtScn`, then tap the letter).
   - `Alt+SysRq+L` — dump a backtrace of every CPU to the kernel log.
     **Do this first**, before rebooting — it's the one thing that can
     actually show which kernel thread/driver is stuck (confirming or
     ruling out RGA, or whatever else).
   - `Alt+SysRq+W` — dump all blocked tasks.
   - `Alt+SysRq+S` then `Alt+SysRq+U` — sync filesystems, then remount
     read-only. Cheap insurance against filesystem corruption right
     before a forced restart.
   - `Alt+SysRq+B` — force an immediate reboot. Better than pulling power:
     the kernel handles it directly, so it works even if systemd/the
     normal shutdown path is itself wedged.

   Verified harmless to test ahead of time with `Alt+SysRq+H` (dumps the
   command list, does nothing disruptive) — confirm it worked via
   `dmesg | grep -i sysrq`.

   **Immediately after `Alt+SysRq+L`/`W`, before `B` (reboot):** if you
   have *any* working shell at all (even just from a previous SSH session
   that's still connected), run the flush command from the top of this
   doc (`sudo systemctl reload orangepi-ramlog.service`) — otherwise the
   backtrace you just captured is lost the instant the RAM log gets wiped
   on reboot. This is not optional; it's the only reason a SysRq dump
   actually survives to be useful afterward.

3. **Same SysRq actions via `/proc/sysrq-trigger`**, if you do have *some*
   working shell (e.g. a local terminal that's still responsive even
   though the GUI/video output is frozen) but no physical keyboard
   shortcut access for some reason:
   ```bash
   echo l | sudo tee /proc/sysrq-trigger   # backtrace — do this first
   echo w | sudo tee /proc/sysrq-trigger   # blocked tasks
   echo s | sudo tee /proc/sysrq-trigger   # sync
   echo u | sudo tee /proc/sysrq-trigger   # remount read-only
   echo b | sudo tee /proc/sysrq-trigger   # force reboot
   ```

4. **Only pull power if none of the above respond at all.**

## After any hang/crash, before resuming work

```bash
journalctl --list-boots                 # confirm there was a gap / hard stop
journalctl --boot=-1 -n 150              # does the previous boot's log just stop dead?
sudo tail -300 /var/log/kern.log         # the real kernel log (root-only) — look for an
                                          # oops/panic/backtrace right before the cutoff
sensors                                  # confirm temps are back to normal
ps aux | grep -E "multistream_poc|gst-launch"   # confirm no stale processes survived
```

## Testing discipline going forward

- Run new/unfamiliar RGA (or any other low-level driver) code under a hard
  `timeout` wrapper so a hang self-terminates the test process instead of
  needing manual `kill -9` loops.
- Check `sensors`/`uptime` right after launching a new test, not only
  after something has already gone wrong.
- The moment a *kernel-level* (`dmesg`) error appears — not just an
  app-level failure — stop and investigate immediately. Don't keep
  iterating on the same call path while it's actively throwing driver
  errors.
- **Flush logs to disk proactively, before each risky test, not just
  after a hang**: `sudo systemctl reload orangepi-ramlog.service`. A
  flush after the fact is useless if the crash happens before you get to
  run it — the whole point is that whatever's in `/var/log` survives even
  if the very next thing that happens is a hard freeze.
