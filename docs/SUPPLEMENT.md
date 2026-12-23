# Supplement to round 7

This tree is Ringmaster 0.7.0 with three additions made after an outside
review of the paper. The library (`src/`, `include/`), `rm_bench`, the
tests and `scripts/round7.sh` are byte for byte those of
`ringmaster-0.7.0.tar.gz`. New here:

- `examples/rm_thresh.c`: a controller with no trials, as a baseline.
- `scripts/supp7.sh`: the runs below.
- `rm_thresh` added to the Makefile and to the virtual-machine test.

It unpacks into `ringmaster-supp/`, beside the `ringmaster/` of round 7, so
that neither disturbs the other. Build and run it only after round 7 has
finished: a compile on other cores would disturb the measurements.

## Why

1. **Is the controller more than it needs to be?** A reviewer will ask
   whether a queue-depth threshold with a check for a shared CPU does as
   well. `rm_thresh` is that: a table of thresholds, found on machine one
   with hindsight and then frozen for machine two.
2. **Traces in every repeat.** Round 7 traced the first repeat of each
   schedule only, and the paper's times to follow a change are read from
   traces.
3. **Phases too short to follow**, to say where adapting stops paying.
4. **The reversal with less CPU work per request.** In REVERSE the rate
   does not show the change of depth. With less work it should; the sweep
   says where the depth test is needed and where the rate would do.

## The baseline

`rm_thresh` runs the workload of `rm_bench` through Ringmaster's public
interface, so only the decision differs: a change of lane is
`rm_pin_lane()`, lazy submission is the library's own, and rule G is
applied from the same prepare times with `rm_flush()`. Held in one state it
makes the same system calls per request as the pinned lane with that submit
policy (checked here on the interrupt lane; part 2c checks all four states
on the hardware).

Every 10 ms it reads the mean number of requests outstanding and the share
of the time its thread spent runnable but waiting for a CPU
(`/proc/thread-self/schedstat`, over the last 8 epochs). The table:

|               | depth below the threshold | at or above it |
|---------------|---------------------------|----------------|
| CPU to itself | `irq`, rule G             | polled lane (`poll=`, `lane=`), lazy (`lazy=`) |
| CPU shared    | `irq`, rule G             | polled lane (`spoll=`, `slane=`), lazy (`slazy=`) |

0 means never, 1 always. The CPU counts as shared at `busy=` percent of
waiting. A choice takes effect after `hold=` epochs.

## How the table is set

Written down before round 7 is seen, and to be followed as written. "Net
of the price" is the paper's Equation 1 with 0.20 per core and a margin of
3%, the controller's own defaults.

- `poll`, `lane`: from round 7's sweep over queue depth with no CPU work.
  The smallest depth from which a polled lane beats `irq` net of the price
  at every deeper depth measured; the threshold goes midway (in powers of
  two) between that depth and the one below. `lane` is the polled lane that
  wins by more there. 0 if none does.
- `lazy`: from round 7's sweep of the two submit policies on `irq` (depths
  8, 32, 128; work per request 0 to 50 us). The threshold, among never, 16,
  64 and always, with the highest mean throughput over that grid.
- `spoll`, `slane`: from the shared phases of DEPTH (depth 128), SHARE and
  DRIFT (depth 32): at each depth the lane among `irq`, `hybrid`, `iopoll`
  that is best net of the price. Threshold 64 if the two depths differ,
  otherwise always or never.
- `slazy`: from the same phases, rule G against lazy on `irq`, the same
  way.
- `busy`: from part 1b here. Midway between the largest waiting share seen
  in a phase with the CPU to itself and the smallest in a shared phase,
  leaving out the first 100 ms of each phase; if the two overlap, the value
  that misplaces the fewest epochs.
- `win=8`, `hold=2`: not tuned.

On machine two the table is used unchanged, beside Ringmaster with its
defaults unchanged.

## Running it

    cd ~ && tar xzf ringmaster-supp-0.7.0.tar.gz && cd ringmaster-supp && make
    sudo sh scripts/supp7.sh build /dev/nvme1n1p1 10 1            # about 45 minutes
    sudo sh scripts/supp7.sh build /dev/nvme1n1p1 10 2 <table>    # about 25 minutes

Each part ends by packing `s7.tar.gz`. Part 2 needs the table, which
comes from round 7 and from part 1.

## Checked before hand-over

- Builds without warnings; the library sources are identical to 0.7.0.
- Held on the interrupt lane with either submit policy, `rm_thresh` makes
  the same system calls per request as the library's pinned lane with that
  policy, within 2% in four settings of depth and work. There are no poll
  queues here, so the polled states wait for part 2c.
- Under AddressSanitizer and UndefinedBehaviorSanitizer, eight tables with
  registered and ordinary I/O run clean; malformed tables are refused.
- On Linux 7.3 with an emulated NVMe drive with poll queues, the twelve
  tests pass and `rm_thresh` changes among `irq`, `iopoll` and `hybrid`
  with no failed request.
- Both parts of `supp7.sh` ran here from a fresh unpack with shortened
  phases. Nothing here measures speed.
