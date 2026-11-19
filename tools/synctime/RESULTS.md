# What one position read costs (SNDRV_PCM_IOCTL_SYNC_PTR)

Measured on the iPod touch 2G, kernel #61 (n72-interim d5d37e337), with
`synctime`: the built-in card playing silence directly (hw:0,0, 16384-frame
buffer), the ioctl called in a tight loop with different flags. Sound muted
at the mixer. A plain system call (getppid) takes 1.8-2.0 us.

| Flags | What runs | 256-frame periods | 1024-frame periods |
|---|---|---|---|
| APPL, AVAIL_MIN | the call and its copies only | 3.9-6.8 us | 3.8-5.7 us |
| AVAIL_MIN | + buffer sync (whole data cache cleaned) | 7.6-13.5 us | 7.0-7.1 us |
| HWSYNC, APPL, AVAIL_MIN | + the driver's pointer read | 13.5-43.4 us | 8.3-20.2 us |
| HWSYNC | pointer read + buffer sync (alsa-lib's hwsync) | 17.1-32.9 us | 12.8-14.2 us |
| none | buffer sync (alsa-lib's sync_ptr) | 7.3-8.7 us | 7.1 us |

The pointer read by where the hardware is in the buffer (sixteenths of the
buffer, first to last, us a call, timing overhead included):

- 256-frame periods (64 LLIs): 27.4 26.5 25.4 24.2 23.1 21.9 21.1 19.9 18.7 17.5 16.5 15.3 14.3 13.2 12.0 10.9
- 1024-frame periods (16 LLIs): 15.3 15.1 14.8 14.5 14.2 14.3 13.8 13.4 13.2 12.9 12.5 12.3 12.0 11.8 11.5 11.0
- 4096-frame periods (4 LLIs): 13.7 13.7 13.5 13.4 12.9 12.9 12.7 12.6 12.1 12.1 11.8 12.0 11.3 11.3 11.0 11.0

Reading:

- The buffer sync is cheap (3-7 us). Kernel #63, which synced only a window
  of the buffer, could not have helped, and did not.
- The pointer read has a fixed part of about 11 us and a part that falls in
  a straight line across the buffer: 0.26 us for each LLI between the one
  playing and the end of the list. That is pl08x_getbytes_chan() walking
  the LLI list (uncached memory) for the residue. On average 8 us of 19 at
  256-frame periods, 2 us of 13 at 1024.
- No single stage is most of the cost.

## As a sound thread meets it

A running player pays about 37 us for the same ioctl (n72prof: 57 % of the
output thread's 11 % of the CPU at 1,700 calls a second), nearly twice the
tight loop. `synctime` again, the card set up as dmix sets its slave (the
kernel silences what was played at every pointer update:
SYNCTIME_SILENCE=1), asleep for a period, then ten calls with alsa-lib's
hwsync flags:

| | 256-frame periods | 1024-frame periods |
|---|---|---|
| first call of a burst | 75.8 us | 72.9 us |
| the other nine, each | 29.7 us | 22.1 us |
| mean of the ten | 34.3 us | 27.1 us |
| mean, caches evicted before each burst | 34.9 us | 27.9 us |
| mean without the silence fill | 29.5 us | 22.7 us |

- That accounts for the running player's figure: bursts after a sleep, with
  the silence fill, cost 34 us a call.
- It is not the caches. 64 KiB of data written and 48 KiB of code run
  before each burst (more than either 16 KiB cache holds) add 0.6 us to the
  mean. (An earlier version of this file said the caches were cold at each
  wake: a guess, and wrong.)
- The silence fill with its buffer sync adds 4 us to every call.
- The first call after the sleep costs 66-82 us whatever the period and
  with or without the silence fill. What is in those 45 us has not been
  separated: the thread wakes about when the period interrupt comes, so
  the interrupt's own work may fall into that call's time.
- So what sound costs is the number of wakes (the period) times the calls
  per wake (about ten, alsa-lib's dmix), each call 22-30 us and the first
  about 75.

What follows:

- The period back at 1024 frames (n72-alpine 0300a8d) is the large gain:
  a player's output thread 3.2 % of the CPU against 11 %.
- A residue in constant time in the PL080 driver (a running total per LLI,
  made when the transfer is prepared) would take the pointer read to its
  fixed 11 us: worth about 15 % of it at 1024-frame periods, 40 % at 256.
  Not written.
- Fewer calls per wake is alsa-lib's side (dmix asks for the pointers about
  ten times a period) or the application's (RetroArch prototype p3: 20 %
  fewer).
