# Tachi Scheduler 0.8

Tachi remains an opt-in scheduler in Control Centre. The default LAVD configuration and the kernel fallback are unchanged.

## Placement

- Window visibility takes priority over game hints. A hidden window loses its boost. During games or on battery it stays off the fastest tier when affinity allows. One already queued on a fast core when that begins has one turn there, then waits in a slower core's queue like other work.
- The profile service publishes Steam reaper and Wine server PIDs. Tachi follows up to 12 ancestors and also considers the foreground window. Wine clients need not be children of wineserver. The thread names of DXVK and VKD3D-Proton come from the builds in Aurora Proton. Names, executable identity, recent CPU bursts and wakeups are hints. They cannot reliably identify every engine thread.
- A helper can inherit up to 4 ms from an urgent waker. An inherited boost cannot extend beyond its source. The half-window renewal remains in place. Shader workers get a narrower 0.5 ms window. Under pressure a sustained helper can receive 2 ms. Recognised FEX processes keep the longer helper window except for background roles.
- After a local search fails, a critical task or the app in front can consider up to 16 CPUs in other clusters. The migration cooldown varies from roughly 0.4 to 3 ms. The scheduler considers remaining execution time and queue depth. A short reservation reduces duplicate attempts on one CPU. Allowed CPU masks, migration restrictions, eligibility and virtual deadlines still apply.
- Live Power Saver moves programs that never sleep to a slower idle core at the scheduler tick, except display and audio work.
- Visible work that never sleeps moves from a slower core to an idle faster one at the scheduler tick, too. Not on battery, in Power Saver, near the heat limit, or for work outside the game while a game runs.
- With every core busy, a waking task that may interrupt one takes a core from other work before one from the app in front, the screen, sound or a game (`preempt_target()`). A game's helpers all wake at once: before 0.6 they took the core of the thread that draws, while the programs behind the game kept theirs.
- A fast core that runs out of work calls for what a slower core runs (`call_up()`): first the app in front, the screen, sound and a game, when they run for 0.25 ms or longer, then other work that never sleeps. The tick makes the same move, but up to a tick later, and between two frames of a game the idle core is gone by then. The same limits apply as at the tick: on battery, in Power Saver, near the heat limit and in a game only the first kind, or a game's own work, moves up.
- With only slow cores idle, the app in front and a game's key threads take a fast core from work that matters less, and that work moves to the slow one (`outranked()`). Not for runs under 0.25 ms, on battery, in Power Saver, or near the heat limit. An idle slow core leaves such a thread in a fast core's queue when it would be done sooner waiting there (`better_left()`). The comparison of finishing times comes from LAVD's `comp_time_gain`; the code is Tachi's own.
- When its own cluster is busy and another has an idle core, ordinary work that runs for 0.1 ms or longer goes there instead of interrupting somebody. Not on battery, in Power Saver, or near the heat limit.
- With every core busy, a task about to queue compares its core's load with two others picked at random and joins the shortest queue (`shorter_queue()`). Idle cores already took work from long queues, but nothing evened out queues while all cores were busy, and one thread in a crowd got a third of another's share.
- A task that sleeps right after it wakes another, four times in a row, leaves its core to the next one it wakes (`left_to()`): programs that send each other messages, or threads that hand work on. That takes less than waking an idle core or interrupting one, and leaves both alone. A run under 0.25 ms follows into another cluster of the same speed: what it is handed is in that cluster's cache. If the task goes on running after all, the tick makes it give way.
- Tasks that wake at the same moment each claim the core they are to take, so that two do not choose the same one. The app in front, the screen, sound and a game do not wait for the time other work is left alone for after it starts, nor behind what was queued there for long.
- A game or app that draws at a steady rate and sleeps for 3 ms or more of each frame has time to spare. For the first 2 ms of such a frame its helpers use idle cores and wait for others instead of interrupting (`on_time()`), and the work behind the game gets on. Later in the frame, or in one without that sleep, they interrupt as before. The threads that draw, play sound or read input always do.
- When a real-time task (sound, for example) takes a core, the task it interrupts moves to an idle core. With none idle it goes on where it was, first in line. A waking task does not choose a core that real-time work holds, as nothing can interrupt that.
- Default slices range from 0.5 to 4 ms. The ordinary slice is 1.6 ms. Explicit slice, granularity and borrowing options fix their respective settings. The existing `--no-focus` comparison mode disables Tachi policy.

## Learning and parallel work

Tachi tracks elapsed CPU bursts separately from capacity-adjusted service. It combines wake frequency, time waiting in a queue, frame phase and repeated communication with other threads. A recurring producer can earn priority by waking a game or render thread. This also covers some lock handoffs without tracing every lock. Wakeups by timers and devices count for nobody: the thread that happens to run at the time did not cause them. Forward inheritance decays and stops after three hops. Hidden status clears learned boosts.

When several workers compete, the initial performance-core budget leaves one fast core available for other work. It contracts under sustained GPU or thermal pressure and can expand when queue delays rise. This is a placement preference. A necessary worker can still run anywhere its affinity allows. Communicating threads can favour the same cluster.

## Signals and fallback behaviour

During a game the loader tries to observe the system Vulkan loader's `vkQueuePresentKHR` entry point and the DRM page flips submitted by KWin and Gamescope. The probes correlate a recent game present with a display controller's submission and completion. The predicted window uses the CPU burst, queue delay and submission lead time, capped at one third of the estimated period. Completions are observed in `drm_send_event_timestamp_locked`, where every driver's pass: Apple's sends them itself, past the usual DRM helper and tracepoint. Frame numbers are optional. This is a timing estimate. It cannot prove which surface reached the display or count missed frames.

Programs that ask Vulkan for the present function through the device call the driver directly, past the loader. Most engines and DXVK (Windows games) do. For those, and for any game when the loader's entry point is silent, Tachi takes the moment a game's thread wakes KWin, Xwayland or Gamescope for the hand-over of a frame (`frame_handed()`). One thread counts until it has been quiet for 0.1 s, at most once in 3 ms. It is an estimate: a game may wake the screen for another reason first. Unsupported KMS paths bypass the display probes. When no reliable match exists, Tachi uses stable DRM delivery cadence where unambiguous. When timing cannot be established, ordinary wakeup priority still works. The loader retries without presentation hooks if the kernel rejects the initial load.

While gaming, Tachi samples supported AGX statistics every 500 ms. Three consecutive samples at or above 94% enable a more conservative CPU policy. A reading below 85% or an invalid sample clears it. A delayed critical thread can suspend GPU-based conservation for two estimated frame periods. Thermal and explicit power-saving preferences remain in force. Die thermal zones are sampled once per second, or those of the CPU cores on Macs without one for the die (M2 Pro and Max). Tachi starts conserving within 5 °C of the highest passive trip and releases at more than 9 °C below it. These are initial tuning values. The loader leaves frequency limits, power budgets and fan controls to the existing services and firmware.

Each core asks the kernel's governor for a speed (`sched/speed.h`). The app in front, the screen, sound and game threads get full speed at once. Other work gets what the core's recent use and the length of its run call for, and full speed after 8 ms without a pause. In Power Saver and near the heat limit urgent work starts at half speed instead. An idle core stops asking after 4 ms, or 40 ms in a game. The kernel assumes full speed for a scheduler that never asks.

Tachi Power publishes a read-only input for the scheduler at `/run/aurora-power-budget/cpu-opp`. Each line gives a representative CPU, kHz, microwatts and the CPUs in the policy. The loader samples current policy frequencies once per second during games. Noncritical work can favour the least costly active cluster that can finish its average burst within one frame, using the device-tree model. Missing data leaves the normal placement policy available.

The scheduler uses the same capacity and frequency factor for CPU and task accounting, falling back to static capacity when frequency scaling is unavailable. The optional statistics include `frame_wakes` (predicted windows) and `cross_llc` (remote queue selections). Neither counter measures completed frames or migrations. Additional counters report producer promotions, energy-based placements and suppressed preemptions. The reported CRTC is the last correlated controller.

## Desktop and Steam integration

The profile service atomically publishes `/run/tachi-game/policy` alongside the original locked game marker. Each T1 record holds the power relay status, live saver preference, PID count and root PIDs. The loader still decides battery status from system power supplies. It polls once per second if neither notifications nor the relay are available. Automatic profile changes can update the adaptive scheduler in place. Fixed profiles and custom flags retain their own loader settings.

On a ranked machine the kernel reports `tachi_adaptive` or `tachi_saver` when Tachi owns automatic placement. Steam checks this at launch. Its watcher can hold one GameMode registration while the tracked processes live, so per-process GameMode rules do not constrain those game threads. Personal GameMode settings or an explicit `AURORA_STEAM_GAMEMODE=1` select the per-PID path. Setting it to 0 disables the watcher. Explicit `AURORA_CORE_PIN=1` or `0` still controls the Aurora launch helper. Existing Vulkan and FEX setup is independent.

Changing schedulers mid-game does not rewrite affinity masks that another program has already applied. Relaunch a game to apply a different launch policy.

## Not taken from LAVD and BPFLand

- LAVD's score for urgency. It needs the wake and wait rates of every task at every switch, and squares and logarithms of them. Tachi knows the app in front, the screen, sound and the game, and learns the threads that hold those up.
- LAVD's watch on locks (futex). Tachi learns threads that repeatedly release a waiting one, and in a test of four threads that share a lock beside 12 busy programs it passed the lock on about 4,600 times a second, LAVD 2,800, BPFLand 1,800 to 3,000 (virtual machine, six equal cores).
- LAVD's boost for tasks woken by devices. It reads the kernel's interrupt count with masks that do not match kernels 7.3 and 7.4 (see `in_interrupt()`).
- LAVD's packing of light work on few cores (`core compaction`). Tachi leaves idle cores asleep by preferring clusters in use.

## Longest wait

A queued task is meant to run within about two seconds, however low its priority and however busy its CPU (`sched/bounds.h`). The kernel ends a scheduler that leaves a task waiting past its limit, 10 seconds here.
