# On hold: real-time scheduling for the event loop

**Not merged. Kept for a hardware measurement.**

Plan item 1.4. The event-loop thread asks for `SCHED_RR` priority 1, directly or through rtkit. A soft `RLIMIT_RTTIME` and a `SIGXCPU` demotion guard it. `seasidectl debug render` reports the priority it got.

## Why it is on hold

- The code was reviewed, tested and benched. The tests pass and the review found no defect. The bench showed no gain: worst-case wake-ups under full CPU load went from 848 to 4034 µs on 32 loaded CPUs, and from 206 to 151 µs on 16. Medians did not change.
- WSL2 and VirtualBox run on Hyper-V, which schedules the virtual CPUs. Thread priority inside the guest cannot be measured there, so the result above proves nothing either way.

## What would unblock it

Run the wake-up bench on bare-metal Linux under load, for example a game plus a parallel compile, once on `main` and once on this branch:

```sh
sudo prlimit --rtprio=1 setpriv --reuid=$(id -u) --regid=$(id -g) --init-groups build/seaside-bench-loop-wakeup
```

Merge only if the p99 and maximum wake-up times drop and nothing else regresses. Drop this file's commit before merging.
