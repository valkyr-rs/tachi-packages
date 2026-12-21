# Tachi Scheduler 0.5

Tachi remains an opt-in scheduler in Control Centre. The default LAVD configuration and the kernel fallback are unchanged.

## Placement

- Window visibility takes priority over game hints. A hidden window loses its boost. During games or on battery it stays off the fastest tier when affinity allows.
- The profile service publishes Steam reaper and Wine server PIDs. Tachi follows up to 12 ancestors and also considers the foreground window. Wine clients need not be children of wineserver. The thread names of DXVK and VKD3D-Proton come from the builds in Aurora Proton. Names, executable identity, recent CPU bursts and wakeups are hints. They cannot reliably identify every engine thread.
- A helper can inherit up to 4 ms from an urgent waker. An inherited boost cannot extend beyond its source. The half-window renewal remains in place. Shader workers get a narrower 0.5 ms window. Under pressure a sustained helper can receive 2 ms. Recognised FEX processes keep the longer helper window except for background roles.
- After a local search fails, a critical task can consider up to 16 CPUs in other clusters. The migration cooldown varies from roughly 0.4 to 3 ms. The scheduler considers remaining execution time and queue depth. A short reservation reduces duplicate attempts on one CPU. Allowed CPU masks, migration restrictions, eligibility and virtual deadlines still apply.
- Live Power Saver moves programs that never sleep to a slower idle core at the scheduler tick, except display and audio work.
- Default slices range from 0.5 to 4 ms. The ordinary slice is 1.6 ms. Explicit slice, granularity and borrowing options fix their respective settings. The existing `--no-focus` comparison mode disables Tachi policy.

## Learning and parallel work

Tachi tracks elapsed CPU bursts separately from capacity-adjusted service. It combines wake frequency, time waiting in a queue, frame phase and repeated communication with other threads. A recurring producer can earn priority by waking a game or render thread. This also covers some lock handoffs without tracing every lock. Forward inheritance decays and stops after three hops. Hidden status clears learned boosts.

When several workers compete, the initial performance-core budget leaves one fast core available for other work. It contracts under sustained GPU or thermal pressure and can expand when queue delays rise. This is a placement preference. A necessary worker can still run anywhere its affinity allows. Communicating threads can favour the same cluster.

## Signals and fallback behaviour

During a game the loader tries to observe the system Vulkan loader's `vkQueuePresentKHR` entry point and the DRM page flips submitted by KWin and Gamescope. The probes correlate a recent game present with a display controller's submission and completion. The predicted window uses the CPU burst, queue delay and submission lead time, capped at one third of the estimated period. This is a timing estimate. It cannot prove which surface reached the display or count missed frames.

Programs that ask Vulkan for the present function through the device call the driver directly, past the loader. Most engines and DXVK (Windows games) do, so their presents are not seen. Private Vulkan loaders and unsupported KMS paths bypass the probes too. When no reliable match exists, Tachi uses stable DRM delivery cadence where unambiguous. When timing cannot be established, ordinary wakeup priority still works. The loader retries without presentation hooks if the kernel rejects the initial load.

While gaming, Tachi samples supported AGX statistics every 500 ms. Three consecutive samples at or above 94% enable a more conservative CPU policy. A reading below 85% or an invalid sample clears it. A delayed critical thread can suspend GPU-based conservation for two estimated frame periods. Thermal and explicit power-saving preferences remain in force. Supported die thermal zones are sampled once per second. Tachi starts conserving within 5 °C of the highest passive trip and releases at more than 9 °C below it. These are initial tuning values. The loader leaves frequency limits, power budgets and fan controls to the existing services and firmware.

Tachi Power publishes a read-only input for the scheduler at `/run/aurora-power-budget/cpu-opp`. Each line gives a representative CPU, kHz, microwatts and the CPUs in the policy. The loader samples current policy frequencies once per second during games. Noncritical work can favour the least costly active cluster that can finish its average burst within one frame, using the device-tree model. Missing data leaves the normal placement policy available.

The scheduler uses the same capacity and frequency factor for CPU and task accounting, falling back to static capacity when frequency scaling is unavailable. The optional statistics include `frame_wakes` (predicted windows) and `cross_llc` (remote queue selections). Neither counter measures completed frames or migrations. Additional counters report producer promotions, energy-based placements and suppressed preemptions. The reported CRTC is the last correlated controller.

## Desktop and Steam integration

The profile service atomically publishes `/run/tachi-game/policy` alongside the original locked game marker. Each T1 record holds the power relay status, live saver preference, PID count and root PIDs. The loader still decides battery status from system power supplies. It polls once per second if neither notifications nor the relay are available. Automatic profile changes can update the adaptive scheduler in place. Fixed profiles and custom flags retain their own loader settings.

On a ranked machine the kernel reports `tachi_adaptive` or `tachi_saver` when Tachi owns automatic placement. Steam checks this at launch. Its watcher can hold one GameMode registration while the tracked processes live, so per-process GameMode rules do not constrain those game threads. Personal GameMode settings or an explicit `AURORA_STEAM_GAMEMODE=1` select the per-PID path. Setting it to 0 disables the watcher. Explicit `AURORA_CORE_PIN=1` or `0` still controls the Aurora launch helper. Existing Vulkan and FEX setup is independent.

Changing schedulers mid-game does not rewrite affinity masks that another program has already applied. Relaunch a game to apply a different launch policy.

## Longest wait

A queued task is meant to run within about two seconds, however low its priority and however busy its CPU (`sched/bounds.h`). The kernel ends a scheduler that leaves a task waiting past its limit, 10 seconds here.
