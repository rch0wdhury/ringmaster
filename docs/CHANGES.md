# Changes

Newest first. Each version was written against what the previous round of
measurements on NVMe showed, so the entries also record why the controller
works the way it does.

- 0.7.0, packaging only (no change to the library, the tests or
  `rm_bench`): README rewritten; user guide (`docs/GUIDE.md`); a minimal
  example (`examples/rm_min.c`); a pkg-config file; `rm_thresh`, the
  threshold-table baseline, and `scripts/supp7.sh` (`docs/SUPPLEMENT.md`).
  The scripts of the earlier measurement rounds were removed.

- 0.7.0: the last three things the sixth NVMe round showed.
  - **Completions are counted a batch at a time.** With 50 us of work per
    request an epoch holds about 200 completions and a reap returns 32 at
    once, so the interrupt lane's epochs alternated between 17.9k and
    20.9k requests per second. A change of lane moved one batch from the
    first epoch on the new lane into the second; a trial of two epochs
    read 4.9% high and took a lane that was 1.3% slower, in 8 of 10 runs
    of that schedule. A count of N completions is now taken to be uncertain
    by the largest batch seen, on both sides of a comparison. At thousands
    of completions per epoch nothing changes; at 200 a trial runs 16
    epochs.
  - **One clock read fewer per request.** `rm_submit()` right after
    `rm_get_sqe()` uses the reading that call just took. On NVMe 0.6.0
    cost 5.7% more CPU per request than bare liburing at depth 32, mostly
    two clock reads per request.
  - **`rm_bench` registers its file and uses fixed buffers by default**,
    for bare liburing and Ringmaster alike; `-U` gives ordinary reads. On
    NVMe the registration cut CPU per request by about 9% for the
    interrupt-driven modes and nearly nothing for the polled ones, so it
    is the baseline to beat. `scripts/round7.sh` is the final run;
    `scripts/sysinfo.sh` describes a machine.
- 0.6.0: what the fifth NVMe round asked for.
  - **A trial is a test that ends when the answer is clear.** It is looked
    at after 2, 4, 8, ... epochs. It wins when its advantage, after the
    price of its CPU, is at least the margin and at least two standard
    errors; it loses when two standard errors more would still not reach
    the margin, or after 64 epochs. While throughput is steady that is the
    two-epoch trial of 0.4.0. When it is not, a lane that is far off costs
    a few epochs and one that is close gets the time it takes to tell.
    0.5.0 instead made every trial up to eight times longer and asked for
    the margin plus a standard error. On a shared CPU it then refused every
    gain under about 10%, and ended 7.5% behind the best fixed mode there.
  - **The standard error is measured at the trial's own time scale.** On a
    shared CPU the thread's time slices alternate, so the noise of single
    10 ms epochs partly cancels. Traced in the development VM, with two
    busy loops on the benchmark's CPU: single epochs spread 41 to 51%,
    means of two epochs 17 to 21%, where independent noise would leave 29
    to 36%. On NVMe (round 5) means of ten epochs spread 2 to 3%. The same
    VM with the CPU to itself shows the opposite: its noise drifts, and
    means of 16 epochs spread up to twice what independent epochs would.
    So the spread is taken over means of blocks of up to 8 epochs and
    scaled from there. Round 6 traces every epoch on NVMe to check this.
  - Under noise a trial starts only against a full history of the home
    lane (64 epochs), and one that took long to lose rests eight times its
    length. The first four epochs after start-up stay out of the history:
    with 0.5.0 a machine still warming up made the first trial fail, and
    static runs at depth 64 and 128 spent their first two seconds on the
    wrong lane.
  - **Fewer clock reads.** One reading serves a whole `rm_reap()` call
    unless it enters the kernel. On NVMe 0.5.0 cost about 150 ns of CPU
    per request more than bare liburing submitting at the wait (7% at
    depth 32), nearly all of it clock reads.
  - **A change of queue depth is a change of workload** (from an outside
    review of 0.5.0). The controller told a workload change by its own
    rate moving 25%, and retried a choice that kept losing up to 64 periods
    apart. With CPU work per request the thread is the bottleneck and the
    rate hardly notices the queue: from depth 32 to 128 with 2 us of work
    the batch rule's rate rose 0.5% on NVMe, while lazy submit went from
    12% worse to 16% better. The review's replay of `rm_flip_step()` put
    the median time to notice at 61 s. Now the number of requests
    outstanding is watched as well (`rate_only = 1`, `rm_bench -X`, turns
    that off), and retries are at most 16 periods apart. The same replay
    gives 0.07 s with the depth and 13 s without. The review proposed a
    10% band for sustained changes of a quiet rate instead; that is here
    as an option (`quiet_band`, `rm_bench -q 10`), off by default, because
    a 0.5% change is below any band and a smaller band costs trials while
    a workload drifts. Round 6 measures all three on NVMe.
  - **A latency target is judged by counting** (same review). With
    `slo_p99_ns` set, the p99 came from a histogram of powers of two:
    requests that all took 80 us were reported as 131 us, a 100 us target
    looked missed, and the batch cap fell from 32 to 1. Now completions
    over the target, and within 20% of it, are counted exactly. The target
    is off by default and no measurement so far used it.
  - The benchmarks report latency from a histogram with 16 buckets to each
    power of two (every p99 so far was a power of two). `rm_bench -K` uses
    a registered file and fixed buffers, for bare liburing as well. The
    benchmark no longer calls `rm_submit()` right before `rm_reap()`.
  - `rm_bench -E file` writes one line per epoch; statistics gained
    `epoch_rate`, `noise`, `noise16`, `trial`, `lazy`, `trial_epochs`.
    `scripts/round6.sh`.
- 0.5.0: two changes the fourth NVMe round asked for.
  - **Trials allow for noise.** A trial of 20 ms compares two lanes well
    while throughput is steady. On a shared CPU it is not, and with 0.4.0
    the controller traded lanes about once a second there and lost 4 to 11%
    to the interrupt lane alone. Now the spread of the home lane's last 16
    epochs sets the terms: above 5% a trial lasts longer (up to 8 times),
    a lane must win by the standard error of the comparison on top of its
    price, and a lane that lost waits longer in proportion, so the share of
    time spent on losing trials stays what it is when the rate is steady.
    A workload move is two epochs outside a band of 25% or three times the
    spread around the rate the lane settled at, or a mean of 16 epochs
    outside what chance allows; the spread is taken from before the move.
    `fixed_trials = 1` (`rm_bench -F`) turns all of it off, for comparison.
  - **The submit policy is chosen by trial**, like the lane (`lazy_mode`:
    1 by trial, the default; 0 always the batch rule; 2 always lazy;
    `rm_bench -Z`). 0.4.0 chose with a rule of thumb, "lazy while the
    thread never waits". On NVMe it engaged seconds late, because time
    spent submitting inside the wait call counted as waiting. On a virtual
    disk, where a submit is dear, laziness won by 76% although the thread
    then waited, so the rule was wrong and not only late. Now the other
    policy is tried for a few epochs every so often and kept if it earns
    the same price a lane has to. One trial runs at a time; a new home
    lane restarts the submit-policy trials, and a new submit policy makes
    the lane controller forget what the home lane delivered before.
  - `lazy_guard` and `lazy_trips` are gone; `lazy_trials` and `lazy_wins`
    count the trials. `rm_bench -N label` copies a label into every JSON
    line. `scripts/round5.sh`.
- 0.4.0: three changes the third NVMe round asked for.
  - **Lane choice by price per core** (`core_price`, default 0.20;
    `probe_noise`, default 0.03). A lane takes over when its gain in
    throughput is at least `core_price` for each extra core it burns. The
    caller's CPU is measured per epoch with the thread's CPU clock; a kernel
    submission thread is charged one core. A lane that burns less may
    deliver that much less. This replaces the two fixed margins, which
    refused gains that cost no CPU (depth 64: polling 5% faster on the same
    core) and had no way to say that polling at depth 8 buys 3% with 0.7 of
    a core. `core_price = 0` (`rm_bench -p 0`) selects the old margins.
  - **Lazy submit while the thread never waits** (`lazy_guard`, default 1;
    replaced in 0.5.0). When the thread always finds completions
    ready, a held-back submit costs nothing and a saved system call is
    throughput: only the batch cap, the delay cap and a wait submit. When
    the thread waits for the device the batch rule is back. Measured with
    0.3.0 at depth 128 with 2 us of work per request: 322k IOPS lazy against
    287k; at depth 32 laziness starves the device, 193k against 259k, which
    the guard notices within an epoch and then retries less and less often.
  - **No spin by default** (`wake_cost_ns = 0`). In three rounds the spin
    before a sleep bought 0 to 2% throughput for 20 to 90% more CPU, and
    cost 20% on a shared CPU. Setting `wake_cost_ns` turns it back on, with
    the guard of 0.3.0, which proved slow to notice a shared CPU outside
    trials.
  - `rm_bench`: a phase with a lower queue depth now really lowers it (0.3.0
    replaced each completion at once, so the last phase of round 3 stayed
    at depth 128); `-p`, `-Z`; `scripts/round4.sh`.
- 0.3.0: the spin before a sleep is turned off while the CPU is shared.
  Measured on NVMe with 0.2.1: with two busy processes on the benchmark's
  CPU the interrupt lane did 115k IOPS with the spin and 143k without, the
  same as bare liburing. The guard watches the thread's involuntary context
  switches once per epoch (`spin_guard`, on by default; `rm_bench -G 0`
  turns it off; `spin_guard_trips` and `spin_off_epochs` count it).
  `rm_bench` schedules can set the queue depth per phase (`:qN`), and
  `scripts/round3.sh` runs a changing workload that moves between depths,
  with repeats. The first two rounds also showed that at depth 32 on a NAND
  drive the modes are within a few percent of each other, so a schedule at
  one depth says little.
- 0.2.1: fixes the request accounting on the two lanes with a kernel
  submission thread (`sqpoll`, `sqiopoll`). 0.2.0 counted submitted requests
  by `io_uring_submit`'s return value, which on such a ring is the number of
  entries the thread has not consumed yet. A quick thread left phantom
  pending entries behind; at queue depth 1 they only accumulate, and a run
  could end in a wait for a completion that was never coming (seen in about
  1 of 10 two-second runs at depth 1 on a 2-core VM; none in 58 runs after
  the fix). Found on 2026-12-21 while scripting a queue-depth sweep. Numbers
  measured on those two lanes with 0.2.0 should be re-measured. The tests
  gain a depth-1 pass over both lanes under a timeout, and
  `scripts/more_runs.sh` holds the follow-up runs.
- 0.2.0: lane choice by measurement instead of rate thresholds; the
  `sqiopoll` lane; a wait with unsent requests is one system call; the batch
  rule's lateness and the spin's hits and misses are counted; `rm_bench`
  gains a bare-liburing mode, CPU accounting, workload schedules with a time
  series and competing CPU load; `rm_bufmgr`; `drift.sh` and `app.sh`.
- 0.1.1: `rm_bench -I` and its use by `scripts/sweep.sh`. In 0.1.0 the
  benchmark always refilled in bursts and then waited, so a pending batch was
  submitted before the rule could hold it and the `max_batch` axis of the
  sweep measured nothing.
