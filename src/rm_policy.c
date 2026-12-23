/* SPDX-License-Identifier: MIT */
#include "rm_policy.h"

#include <string.h>

static bool usable(unsigned mask, enum rm_lane l)
{
	return (mask & RM_LANE_BIT(l)) != 0;
}

/* Hybrid sleeps before it polls, so it is the cheaper polled lane. */
static bool pick_polled(unsigned mask, enum rm_lane *out)
{
	if (usable(mask, RM_LANE_HYBRID)) {
		*out = RM_LANE_HYBRID;
		return true;
	}
	if (usable(mask, RM_LANE_IOPOLL)) {
		*out = RM_LANE_IOPOLL;
		return true;
	}
	return false;
}

static enum rm_lane first_usable(unsigned mask, enum rm_lane fallback)
{
	static const enum rm_lane order[] = {
		RM_LANE_IRQ, RM_LANE_HYBRID, RM_LANE_IOPOLL, RM_LANE_SQPOLL,
		RM_LANE_SQIOPOLL
	};

	for (unsigned i = 0; i < sizeof(order) / sizeof(order[0]); i++)
		if (usable(mask, order[i]))
			return order[i];
	return fallback;
}

void rm_policy_init(struct rm_policy_state *st, const struct rm_policy_cfg *cfg,
		    enum rm_lane start)
{
	memset(st, 0, sizeof(*st));
	st->lane = start;
	st->home = start;
	st->batch_cap = cfg->max_batch ? cfg->max_batch : 1;
	st->defer_cap_ns = cfg->max_defer_ns;
	/* every other lane is due for a first trial as soon as the start
	 * lane has been measured */
	for (unsigned l = 0; l < RM_LANE_COUNT; l++) {
		st->backoff[l] = 1;
		st->since[l] = RM_PROBE_DUE;
	}
}

/*
 * Lane choice by measurement.
 *
 * A threshold on the completion rate cannot find a better lane: the rate it
 * sees is capped by the lane it is on. So try the others. Every period the
 * controller routes to one other lane for a few epochs and compares the
 * completion rate with what the home lane just delivered. The faster lane
 * becomes home, except that a lane which spins or holds a core has to be
 * faster by a margin, and loses its place when the margin halves: polling
 * must pay for its CPU. A lane that loses is retried later and later; a
 * change in the home rate brings every lane back up for a trial at once.
 */
static bool holds_core(enum rm_lane l)
{
	return l == RM_LANE_SQPOLL || l == RM_LANE_SQIOPOLL;
}

/* CPU appetite: a lane further up has to earn its place. */
static unsigned appetite(enum rm_lane l)
{
	switch (l) {
	case RM_LANE_IRQ:	return 0;
	case RM_LANE_HYBRID:	return 1;
	case RM_LANE_IOPOLL:	return 2;
	case RM_LANE_SQPOLL:	return 3;
	case RM_LANE_SQIOPOLL:	return 4;
	default:		return 5;
	}
}

/* Square root without libm: the library asks nothing of its user's link
 * line. Newton's method; ample for a standard deviation. */
static double rm_sqrt(double x)
{
	double r = x > 1 ? x : 1;

	if (x <= 0)
		return 0;
	for (int i = 0; i < 40; i++)
		r = 0.5 * (r + x / r);
	return r;
}

/* ---- what a steady state has delivered lately ---- */

static void track_reset(struct rm_track *t, double floor)
{
	t->n = 0;
	t->pos = 0;
	t->ref = 0;
	t->ref_sum = 0;
	t->ref_n = 0;
	t->ref_quiet = false;
	t->dref = 0;
	t->dref_sum = 0;
	t->dref_n = 0;
	t->out = 0;
	t->floor = floor;
}

/* Mean of the latest n entries of one of the track's rings, leaving out
 * the newest skip. */
static double ring_mean(const struct rm_track *t, const double *a,
			unsigned skip, unsigned n)
{
	double sum = 0;

	if (skip >= t->n)
		return 0;
	if (n > t->n - skip)
		n = t->n - skip;
	for (unsigned i = 0; i < n; i++)
		sum += a[(t->pos + 2 * RM_PROBE_HIST - 1 - skip - i) %
			 RM_PROBE_HIST];
	return n ? sum / n : 0;
}

/* Mean rate, mean CPU and relative spread (standard deviation over mean)
 * of up to n epochs, leaving out the newest skip. Returns how many epochs
 * that was; the spread is 0 for fewer than four. */
static unsigned track_stats(const struct rm_track *t, unsigned skip, unsigned n,
			    double *rate, double *cores, double *spread)
{
	double sum = 0, sq = 0, sc = 0, mean;

	if (skip >= t->n)
		n = 0;
	else if (n > t->n - skip)
		n = t->n - skip;
	for (unsigned i = 0; i < n; i++) {
		unsigned k = (t->pos + 2 * RM_PROBE_HIST - 1 - skip - i) %
			     RM_PROBE_HIST;

		sum += t->rate[k];
		sq += t->rate[k] * t->rate[k];
		sc += t->cores[k];
	}
	mean = n ? sum / n : 0;
	if (rate)
		*rate = mean;
	if (cores)
		*cores = n ? sc / n : 0;
	if (spread) {
		double var = n ? sq / n - mean * mean : 0;

		*spread = n >= 4 && mean > 0 && var > 0
				? rm_sqrt(var / (mean * mean)) : 0;
	}
	return n;
}

/* The spread of the last RM_PROBE_NOISE_WIN single epochs, and until there
 * are that many, no less than the state before showed. */
static double track_noise(const struct rm_track *t)
{
	double sp;

	track_stats(t, 0, RM_PROBE_NOISE_WIN, NULL, NULL, &sp);
	if (t->n < RM_PROBE_NOISE_WIN && sp < t->floor)
		sp = t->floor;
	return sp;
}

/* Relative spread of the means of the latest complete blocks of b epochs,
 * at most max of them. Returns how many blocks that was. */
static unsigned track_block_spread(const struct rm_track *t, unsigned b,
				   unsigned max, double *spread)
{
	unsigned nb = t->n / b;
	double sum = 0, sq = 0, mean, var;

	if (nb > max)
		nb = max;
	for (unsigned i = 0; i < nb; i++) {
		double m = 0;

		for (unsigned j = 0; j < b; j++)
			m += t->rate[(t->pos + 2 * RM_PROBE_HIST - 1 -
				      (i * b + j)) % RM_PROBE_HIST];
		m /= b;
		sum += m;
		sq += m * m;
	}
	mean = nb ? sum / nb : 0;
	/* few blocks: the unbiased estimate */
	var = nb > 1 ? (sq / nb - mean * mean) * nb / (nb - 1) : 0;
	*spread = mean > 0 && var > 0 ? rm_sqrt(var / (mean * mean)) : 0;
	return nb;
}

/* The variance, relative to the mean squared, of a mean of k epochs of this
 * state: measured over blocks of the largest size up to k and 8 that the
 * history holds RM_TRACK_BLOCKS of, and scaled from there to k. */
static double track_var(const struct rm_track *t, unsigned k)
{
	unsigned b = 8;
	double sp;

	if (!k)
		k = 1;
	while (b > 1 && (b > k || t->n < RM_TRACK_BLOCKS * b))
		b /= 2;
	if (track_block_spread(t, b, RM_PROBE_NOISE_WIN, &sp) < RM_TRACK_SETTLE)
		sp = 0;
	if (b == 1 && t->n < RM_PROBE_NOISE_WIN && sp < t->floor)
		sp = t->floor;
	return sp * sp * (double)b / (double)k;
}

double rm_track_noise(const struct rm_track *t)
{
	return track_noise(t);
}

double rm_track_se(const struct rm_track *t, unsigned k)
{
	return rm_sqrt(track_var(t, k));
}

/* Adds an epoch and nothing else. */
static void track_add(struct rm_track *t, const struct rm_epoch_sample *s)
{
	t->rate[t->pos] = s->raw_rate;
	t->cores[t->pos] = s->cores;
	t->depth[t->pos] = s->depth;
	t->done[t->pos] = s->completed > UINT32_MAX ? UINT32_MAX
						     : (uint32_t)s->completed;
	t->batch[t->pos] = s->batch > UINT16_MAX ? UINT16_MAX
						  : (uint16_t)s->batch;
	t->pos = (t->pos + 1) % RM_PROBE_HIST;
	if (t->n < RM_PROBE_HIST)
		t->n++;
}

/* A trial was won: its epochs are the new state's history. */
static void track_adopt(struct rm_track *t, const struct rm_track *tri,
			double floor)
{
	double mean;

	*t = *tri;
	t->floor = floor;
	t->out = 0;
	t->ref_quiet = false;
	t->ref_n = track_stats(t, 0, RM_PROBE_NOISE_WIN, &mean, NULL, NULL);
	t->ref_sum = mean * t->ref_n;
	t->ref = t->ref_n >= RM_TRACK_SETTLE ? mean : 0;
	mean = ring_mean(t, t->depth, 0, RM_PROBE_NOISE_WIN);
	t->dref_n = mean > 0 ? t->ref_n : 0;
	t->dref_sum = mean * t->dref_n;
	t->dref = t->dref_n >= RM_TRACK_SETTLE ? mean : 0;
}

/* Has the queue got deeper or shallower? The mean depth of the latest
 * RM_TRACK_DEPTH_WIN epochs against the depth this state settled at, with
 * the band of the rate and one request of slack. Depth is steady where the
 * rate is not, so no allowance for noise is made. The settled depth is the
 * mean of the state's first RM_PROBE_NOISE_WIN epochs inside the band. */
static bool depth_moved(struct rm_track *t, double depth)
{
	double sum = 0, d;
	unsigned k = 0;

	if (depth <= 0)
		return false;		/* not known */
	if (t->dref_n >= RM_TRACK_SETTLE) {
		unsigned n = t->n < RM_TRACK_DEPTH_WIN ? t->n : RM_TRACK_DEPTH_WIN;

		for (unsigned i = 0; i < n; i++) {
			double v = t->depth[(t->pos + 2 * RM_PROBE_HIST - 1 - i) %
					    RM_PROBE_HIST];

			if (v > 0) {
				sum += v;
				k++;
			}
		}
		d = sum / k - t->dref;	/* k >= 1: this epoch's is known */
		if (d < 0)
			d = -d;
		if (d > RM_TRACK_BAND * t->dref + 1.0)
			return true;
	}
	if (t->dref_n < RM_PROBE_NOISE_WIN) {
		t->dref_sum += depth;
		t->dref = t->dref_sum / ++t->dref_n;
	}
	return false;
}

/* Adds an epoch. True when the workload moved; the track then starts again
 * from this epoch. */
static bool track_push(struct rm_track *t, const struct rm_epoch_sample *s,
		       const struct rm_policy_cfg *cfg)
{
	bool plain = cfg->fixed_trials;
	double rate = s->raw_rate, depth = s->depth;
	double sp = 0, tol, d, mean, band = RM_TRACK_BAND;
	unsigned older;

	track_add(t, s);

	if (!cfg->rate_only && depth_moved(t, depth))
		goto moved;
	if (t->ref_n < RM_TRACK_SETTLE) {
		/* the first epochs say what the rate is */
		t->ref_sum += rate;
		if (++t->ref_n == RM_TRACK_SETTLE)
			t->ref = t->ref_sum / t->ref_n;
		return false;
	}
	/* A plain move. The spread is that of the epochs before this one,
	 * and before the one that was already outside the band. */
	older = track_stats(t, t->out + 1, RM_PROBE_NOISE_WIN, NULL, NULL, &sp);
	if (older < RM_PROBE_NOISE_WIN && sp < t->floor)
		sp = t->floor;
	if (plain)
		sp = 0;		/* the fixed band only */
	tol = 3.0 * sp;
	if (tol < RM_TRACK_BAND)
		tol = RM_TRACK_BAND;
	d = rate - t->ref;
	if (d < 0)
		d = -d;
	if (d > tol * t->ref) {
		if (++t->out < 2)
			return false;
		goto moved;
	}
	t->out = 0;
	if (t->ref_n < RM_PROBE_NOISE_WIN) {
		/* still settling: epochs inside the band refine the rate */
		t->ref_sum += rate;
		t->ref = t->ref_sum / ++t->ref_n;
		/* quiet, if these were this state's first epochs in a row
		 * and they hardly differ */
		if (t->ref_n == RM_PROBE_NOISE_WIN &&
		    t->n == RM_PROBE_NOISE_WIN) {
			track_stats(t, 0, RM_PROBE_NOISE_WIN, NULL, NULL, &sp);
			t->ref_quiet = sp <= RM_TRACK_QUIET;
		}
		return false;
	}
	/* A move hidden in the noise. Two means of RM_PROBE_NOISE_WIN epochs
	 * differ by sqrt(2 / RM_PROBE_NOISE_WIN) of the spread, by chance. */
	track_stats(t, 0, RM_PROBE_NOISE_WIN, &mean, NULL, &sp);
	/* A modest shift of the rate can reverse which choice is best. If
	 * asked to, look again sooner when the settled rate and the latest
	 * epochs are both quiet and do not overlap. */
	if (!plain && cfg->quiet_band > 0 && t->ref_quiet &&
	    sp <= RM_TRACK_QUIET && t->n >= 2 * RM_PROBE_NOISE_WIN)
		band = cfg->quiet_band;
	if (plain)
		sp = 0;
	tol = 3.0 * sp * rm_sqrt(2.0 / RM_PROBE_NOISE_WIN);
	if (tol < band)
		tol = band;
	d = mean - t->ref;
	if (d < 0)
		d = -d;
	if (d <= tol * t->ref)
		return false;
moved:
	track_reset(t, sp);
	track_add(t, s);
	t->ref_sum = rate;
	t->ref_n = 1;
	if (depth > 0) {
		t->dref_sum = depth;
		t->dref_n = 1;
		t->dref = depth;
	}
	return true;
}

/* Is the next trial due? What has not lost since things last changed is
 * tried again after one period; what has lost waits twice as long each
 * time, RM_PROBE_BACKOFF_MAX periods at most. And a trial that took long
 * to lose was close: it rests RM_TRIAL_REST times its length, so that
 * close calls cannot fill the time. */
static bool trial_due(unsigned since, unsigned period, unsigned backoff,
		      unsigned last_len)
{
	uint64_t wait = (uint64_t)period * (backoff ? backoff : 1);

	if (backoff > 1 && wait < (uint64_t)RM_TRIAL_REST * last_len)
		wait = (uint64_t)RM_TRIAL_REST * last_len;
	return since >= wait;
}

enum { RM_TRIAL_MORE, RM_TRIAL_WIN, RM_TRIAL_LOSE };

/* How far the count behind a mean of the latest n epochs can be off because
 * completions arrive in batches: the largest batch seen, here or on the
 * other side of the comparison (*batch carries it in and out), over the
 * completions counted. Squared, to add to a variance; 0 if not known. */
static double track_grain(const struct rm_track *t, unsigned n, double *batch)
{
	double done = 0, g;

	if (n > t->n)
		n = t->n;
	for (unsigned i = 0; i < n; i++) {
		unsigned k = (t->pos + 2 * RM_PROBE_HIST - 1 - i) % RM_PROBE_HIST;

		done += t->done[k];
		if (t->batch[k] > *batch)
			*batch = t->batch[k];
	}
	if (done <= 0 || *batch <= 0)
		return 0;
	g = *batch / done;
	return g * g;
}

/* How many of the home state's latest epochs a trial of n epochs is held
 * against: as many, and RM_TRIAL_REF at least, if there are that many. */
static unsigned home_window(const struct rm_track *home, unsigned n)
{
	unsigned m = n < RM_TRIAL_REF ? RM_TRIAL_REF : n;

	return m < home->n ? m : home->n;
}

/* The trial so far against the home state's last m epochs. excess is the
 * advantage of what is on trial over the home state, less its price and
 * the margin: at zero the two are of equal worth. */
static int trial_verdict(const struct rm_track *home, const struct rm_track *tri,
			 unsigned m, double excess, double margin,
			 const struct rm_policy_cfg *cfg, unsigned min_len)
{
	unsigned n = tri->n, look = min_len ? min_len : 1;
	double vt, vh, se, batch = 0, grain;

	/* The trial is looked at when it has run its shortest length, twice
	 * that, four times, and so on: every look is a chance to be fooled,
	 * and a few looks at doubling lengths cost next to nothing in time. */
	while (look < n)
		look *= 2;
	if (n < look && n < RM_TRIAL_MAX)
		return RM_TRIAL_MORE;
	if (cfg->fixed_trials)
		return excess >= 0 ? RM_TRIAL_WIN : RM_TRIAL_LOSE;
	/* The trial's own epochs say how noisy it is once there are enough
	 * of them; until then, and at least, it is as noisy as home. */
	vh = track_var(home, n);
	vt = track_var(tri, n);
	if (vt < vh)
		vt = vh;
	/* and each count is off by up to the largest batch either side saw:
	 * find that batch first, then take both errors */
	track_grain(home, m, &batch);
	grain = track_grain(tri, n, &batch);
	grain += track_grain(home, m, &batch);
	se = RM_TRIAL_Z * rm_sqrt(vt + track_var(home, m) + grain);
	if (excess >= 0 && excess + margin >= se)
		return RM_TRIAL_WIN;
	if (excess + se < 0 || n >= RM_TRIAL_MAX)
		return RM_TRIAL_LOSE;
	return RM_TRIAL_MORE;
}

/* Is the home state known well enough to hold something against it? Its
 * mean has to be good to within the margin, or rest on RM_TRIAL_REF epochs:
 * a trial cannot be surer than its reference. */
static bool ref_ready(const struct rm_track *home, double margin,
		      const struct rm_policy_cfg *cfg)
{
	if (home->n < RM_TRACK_SETTLE)
		return false;
	double batch = 0;

	if (cfg->fixed_trials || home->n >= RM_TRIAL_REF)
		return true;
	return RM_TRIAL_Z * rm_sqrt(track_var(home, home->n) +
				    track_grain(home, home->n, &batch)) <= margin;
}

/* The margin between equals, as the configuration has it. */
static double cfg_margin(const struct rm_policy_cfg *cfg)
{
	double m = cfg->core_price > 0 ? cfg->probe_noise : cfg->probe_gain;

	return m > 0 ? m : 0;
}

static void go_home(struct rm_policy_state *st)
{
	st->lane = st->home;
	st->probing = false;
	st->settle = 1;	/* the next epoch mixes two lanes: do not judge it */
	st->dwell = 0;
}

static void step_probe(struct rm_policy_state *st,
		       const struct rm_policy_cfg *cfg,
		       const struct rm_epoch_sample *s, unsigned mask)
{
	unsigned period = cfg->probe_period_epochs;
	unsigned len = cfg->probe_len_epochs ? cfg->probe_len_epochs : 1;

	if (len > RM_TRIAL_MAX)
		len = RM_TRIAL_MAX;

	if (!usable(mask, st->home)) {
		st->home = first_usable(mask, st->home);
		track_reset(&st->trk, 0);
		go_home(st);
		return;
	}
	if (!usable(mask, st->lane)) {
		/* the lane on trial refused the I/O */
		st->since[st->lane] = 0;
		go_home(st);
		return;
	}
	if (st->settle) {
		st->settle--;
		return;
	}

	if (st->probing) {
		enum rm_lane t = st->lane;
		double pr, pc, hr, hc, excess, margin = cfg_margin(cfg);
		unsigned n, m;
		int v;

		track_add(&st->tri, s);
		n = track_stats(&st->tri, 0, RM_PROBE_HIST, &pr, &pc, NULL);
		m = home_window(&st->trk, n);
		track_stats(&st->trk, 0, m, &hr, &hc, NULL);
		if (hr <= 0) {
			excess = -1.0;
		} else if (cfg->core_price > 0) {
			/* What the lane on trial burns beyond the home lane:
			 * the caller's own CPU as measured, and one core for
			 * a kernel submission thread, which spins while there
			 * is work. Each extra core has to buy core_price more
			 * throughput; a lane that burns less may deliver that
			 * much less. probe_noise keeps two lanes of equal
			 * worth from trading places. */
			double extra = (pc + (holds_core(t) ? 1.0 : 0.0)) -
				       (hc + (holds_core(st->home) ? 1.0 : 0.0));

			excess = pr / hr - 1.0 - cfg->core_price * extra -
				 cfg->probe_noise;
		} else {
			bool up = appetite(t) > appetite(st->home);
			double g = holds_core(up ? t : st->home)
					? cfg->probe_gain_core : cfg->probe_gain;

			excess = up ? pr / hr - (1.0 + g)
				    : pr / hr - 1.0 / (1.0 + 0.5 * g);
			margin = up ? g : 0;
		}
		v = trial_verdict(&st->trk, &st->tri, m, excess, margin, cfg,
				  len);
		if (v == RM_TRIAL_MORE)
			return;
		st->probes++;
		st->trial_epochs += n;
		st->since[t] = 0;
		st->last_len[t] = n;
		if (v == RM_TRIAL_LOSE) {
			if (st->backoff[t] < RM_PROBE_BACKOFF_MAX)
				st->backoff[t] *= 2;
			go_home(st);
			return;
		}
		st->probe_wins++;
		st->since[st->home] = 0;
		st->home = t;
		/* The trial's epochs are the new home lane's history. Until
		 * there are enough of them, plan for the noise seen so far. */
		track_adopt(&st->trk, &st->tri, track_noise(&st->trk));
		for (unsigned l = 0; l < RM_LANE_COUNT; l++)
			st->backoff[l] = 1;
		st->probing = false;
		st->dwell = 0;
		return;
	}

	/* at home */
	if (st->hold)
		return;		/* the submit policy is on trial: sit still */
	if (st->age < UINT32_MAX)
		st->age++;
	if (s->completed < RM_PROBE_MIN_SAMPLES) {
		/* Too quiet to compare lanes, and polling a quiet device
		 * buys nothing: fall back to interrupts. */
		if (++st->idle_n >= RM_PROBE_IDLE_EPOCHS &&
		    appetite(st->home) > 0 && usable(mask, RM_LANE_IRQ)) {
			st->home = RM_LANE_IRQ;
			track_reset(&st->trk, 0);
			st->idle_n = 0;
			go_home(st);
		}
		return;
	}
	st->idle_n = 0;
	if (st->age <= RM_PROBE_STARTUP)
		return;

	if (track_push(&st->trk, s, cfg)) {
		/* the workload moved: every lane is worth a new look */
		for (unsigned l = 0; l < RM_LANE_COUNT; l++) {
			st->backoff[l] = 1;
			st->since[l] = RM_PROBE_DUE;
			st->last_len[l] = 0;
		}
	}
	for (unsigned l = 0; l < RM_LANE_COUNT; l++)
		if (st->since[l] < UINT32_MAX)
			st->since[l]++;
	if (st->age < RM_PROBE_WARMUP ||
	    !ref_ready(&st->trk, cfg_margin(cfg), cfg))
		return;

	for (unsigned i = 0; i < RM_LANE_COUNT; i++) {
		enum rm_lane c = (enum rm_lane)((st->next + i) % RM_LANE_COUNT);

		if (c == st->home || !usable(mask, c))
			continue;
		if (!trial_due(st->since[c], period, st->backoff[c],
			       st->last_len[c]))
			continue;
		st->next = ((unsigned)c + 1) % RM_LANE_COUNT;
		st->lane = c;
		st->probing = true;
		track_reset(&st->tri, 0);
		st->settle = 1;
		st->dwell = 0;
		return;
	}
}

void rm_policy_rebase(struct rm_policy_state *st)
{
	track_reset(&st->trk, track_noise(&st->trk));
}

static enum rm_lane want_lane(const struct rm_policy_state *st,
			      const struct rm_policy_cfg *cfg,
			      const struct rm_epoch_sample *s, unsigned mask)
{
	enum rm_lane polled;
	bool has_polled = pick_polled(mask, &polled);
	enum rm_lane calm = usable(mask, RM_LANE_IRQ) ? RM_LANE_IRQ : st->lane;

	if (cfg->rate_sqpoll > 0 && usable(mask, RM_LANE_SQPOLL)) {
		if (s->io_rate >= cfg->rate_sqpoll)
			return RM_LANE_SQPOLL;
		/* leave SQPOLL only once the rate is clearly lower */
		if (st->lane == RM_LANE_SQPOLL &&
		    s->io_rate >= 0.7 * cfg->rate_sqpoll)
			return RM_LANE_SQPOLL;
	}
	if (s->io_rate >= cfg->rate_hi)
		return has_polled ? polled : calm;
	if (s->io_rate <= cfg->rate_lo)
		return calm;
	/* between the thresholds: stay, unless we just fell out of SQPOLL */
	if (st->lane == RM_LANE_SQPOLL)
		return has_polled ? polled : calm;
	return st->lane;
}

static void step_caps(struct rm_policy_state *st,
		      const struct rm_policy_cfg *cfg,
		      const struct rm_epoch_sample *s)
{
	unsigned max_batch = cfg->max_batch ? cfg->max_batch : 1;

	if (!cfg->slo_p99_ns) {
		st->batch_cap = max_batch;
		st->defer_cap_ns = cfg->max_defer_ns;
		return;
	}
	if (s->completed < 16)
		return;		/* too few samples to judge a tail */

	if (s->counted ? s->over * 100 > s->completed
		       : s->p99_ns > cfg->slo_p99_ns) {
		/* more than one in a hundred over the target:
		 * multiplicative decrease */
		st->batch_cap = st->batch_cap > 1 ? st->batch_cap / 2 : 1;
		st->defer_cap_ns /= 2;
		if (st->defer_cap_ns < RM_MIN_DEFER_NS)
			st->defer_cap_ns = RM_MIN_DEFER_NS;
		if (st->defer_cap_ns > cfg->max_defer_ns)
			st->defer_cap_ns = cfg->max_defer_ns;
	} else if (s->counted ? s->near * 100 <= s->completed
			      : s->p99_ns * 10 < cfg->slo_p99_ns * 8) {
		/* additive increase while comfortably inside the target:
		 * at most one in a hundred within 20% of it */
		uint64_t step = cfg->max_defer_ns / 16 + 1;

		if (st->batch_cap < max_batch)
			st->batch_cap++;
		st->defer_cap_ns += step;
		if (st->defer_cap_ns > cfg->max_defer_ns)
			st->defer_cap_ns = cfg->max_defer_ns;
	}
}

void rm_policy_step(struct rm_policy_state *st, const struct rm_policy_cfg *cfg,
		    const struct rm_epoch_sample *s)
{
	unsigned mask = s->avail_mask & ~s->faulted_mask;
	enum rm_lane want;

	step_caps(st, cfg, s);
	st->dwell++;

	if (cfg->probe_period_epochs) {
		step_probe(st, cfg, s, mask);
		return;
	}

	if (!usable(mask, st->lane)) {
		/* the current lane is gone: leave at once, ignoring dwell */
		want = first_usable(mask, st->lane);
		if (want != st->lane) {
			st->lane = want;
			st->dwell = 0;
		}
		return;
	}

	want = want_lane(st, cfg, s, mask);
	if (want == st->lane)
		return;
	if (st->dwell <= cfg->min_dwell_epochs)
		return;
	st->lane = want;
	st->dwell = 0;
}

uint64_t rm_batch_delay(unsigned n, uint64_t base_ns, uint64_t sum_rel_ns,
			uint64_t now_ns)
{
	uint64_t since;

	if (!n || now_ns <= base_ns)
		return 0;
	since = now_ns - base_ns;
	/* sum over i of (now - t_i) = n * (now - base) - sum of (t_i - base) */
	if ((uint64_t)n * since < sum_rel_ns)
		return 0;	/* now is before the last prepare time */
	return (uint64_t)n * since - sum_rel_ns;
}

bool rm_batch_should_flush(unsigned n, uint64_t base_ns, uint64_t sum_rel_ns,
			   uint64_t now_ns, unsigned batch_cap,
			   uint64_t submit_cost_ns, uint64_t defer_cap_ns)
{
	if (!n)
		return false;
	if (n >= batch_cap)
		return true;
	if (now_ns >= base_ns && now_ns - base_ns >= defer_cap_ns)
		return true;
	return rm_batch_delay(n, base_ns, sum_rel_ns, now_ns) >= submit_cost_ns;
}

uint64_t rm_batch_deadline(unsigned n, uint64_t base_ns, uint64_t sum_rel_ns,
			   uint64_t submit_cost_ns, uint64_t defer_cap_ns)
{
	uint64_t by_delay, by_cap;

	if (!n)
		return UINT64_MAX;
	/* smallest d with n * d - sum_rel >= cost; a submit that is never
	 * worth its price (lazy) leaves only the cap */
	if (submit_cost_ns == UINT64_MAX)
		by_delay = UINT64_MAX;
	else
		by_delay = base_ns + (submit_cost_ns + sum_rel_ns + n - 1) / n;
	by_cap = defer_cap_ns > UINT64_MAX - base_ns ? UINT64_MAX
						      : base_ns + defer_cap_ns;
	return by_delay < by_cap ? by_delay : by_cap;
}

uint64_t rm_spin_budget_ns(enum rm_lane lane, uint64_t wake_cost_ns)
{
	if (lane == RM_LANE_IOPOLL || lane == RM_LANE_HYBRID)
		return 0;
	return wake_cost_ns;
}

bool rm_spin_guard_step(struct rm_spin_guard *g, bool preempted)
{
	unsigned n;

	if (g->hold) {
		g->off_epochs++;
		if (--g->hold)
			return false;
		g->hist = 0;
		g->since = 0;
		return true;		/* try the spin again */
	}
	g->hist = ((g->hist << 1) | (preempted ? 1u : 0u)) & 0xfu;
	if (g->since < UINT32_MAX)
		g->since++;
	n = (g->hist & 1u) + ((g->hist >> 1) & 1u) + ((g->hist >> 2) & 1u) +
	    ((g->hist >> 3) & 1u);
	if (n < 3)
		return true;
	/* tripped again right after a retry: the CPU is still shared */
	if (g->backoff && g->since <= RM_GUARD_RETRY)
		g->backoff = g->backoff * 2 > RM_GUARD_HOLD_MAX
				? RM_GUARD_HOLD_MAX : g->backoff * 2;
	else
		g->backoff = RM_GUARD_HOLD_MIN;
	g->hold = g->backoff;
	g->hist = 0;
	g->trips++;
	return false;
}

/* ---- the submit policy, chosen like the lane ---- */

void rm_flip_reset(struct rm_flip *f)
{
	track_reset(&f->trk, track_noise(&f->trk));
	f->backoff = 1;
	f->since = RM_PROBE_DUE;	/* due as soon as there is history */
	if (f->trying) {
		f->trying = false;
		f->settle = 1;
	}
}

bool rm_flip_step(struct rm_flip *f, const struct rm_policy_cfg *cfg,
		  const struct rm_epoch_sample *s)
{
	unsigned period = cfg->probe_period_epochs;
	unsigned len = cfg->probe_len_epochs ? cfg->probe_len_epochs : 1;

	if (len > RM_TRIAL_MAX)
		len = RM_TRIAL_MAX;
	if (!period)
		return f->lazy;
	if (!f->backoff)
		f->backoff = 1;
	if (f->settle) {
		f->settle--;
		return f->trying ? !f->lazy : f->lazy;
	}

	if (f->trying) {
		double pr, pc, hr, hc, excess;
		unsigned n, m;
		int v;

		track_add(&f->tri, s);
		n = track_stats(&f->tri, 0, RM_PROBE_HIST, &pr, &pc, NULL);
		m = home_window(&f->trk, n);
		track_stats(&f->trk, 0, m, &hr, &hc, NULL);
		/* the same terms as for a lane: the price of its CPU and the
		 * margin between equals */
		excess = hr > 0 ? pr / hr - 1.0 - cfg->core_price * (pc - hc) -
				  cfg->probe_noise
				: -1.0;
		v = trial_verdict(&f->trk, &f->tri, m, excess, cfg->probe_noise,
				  cfg, len);
		if (v == RM_TRIAL_MORE)
			return !f->lazy;
		f->trials++;
		f->trial_epochs += n;
		f->since = 0;
		f->last_len = n;
		f->trying = false;
		f->settle = 1;
		if (v == RM_TRIAL_WIN) {
			f->wins++;
			f->lazy = !f->lazy;
			f->backoff = 1;
			track_adopt(&f->trk, &f->tri, track_noise(&f->trk));
		} else if (f->backoff < RM_PROBE_BACKOFF_MAX) {
			f->backoff *= 2;
		}
		return f->lazy;
	}

	/* steady */
	if (s->completed < RM_PROBE_MIN_SAMPLES)
		return f->lazy;	/* too quiet to compare anything */
	if (f->age <= RM_PROBE_STARTUP) {
		f->age++;
		return f->lazy;
	}
	if (track_push(&f->trk, s, cfg)) {
		/* the workload moved: the other policy is worth a new look */
		f->backoff = 1;
		f->since = RM_PROBE_DUE;
	}
	if (f->since < UINT32_MAX)
		f->since++;
	if (!ref_ready(&f->trk, cfg->probe_noise, cfg))
		return f->lazy;
	if (!trial_due(f->since, period, f->backoff, f->last_len))
		return f->lazy;
	f->trying = true;
	f->settle = 1;		/* the change itself is not measured */
	track_reset(&f->tri, 0);
	return !f->lazy;
}
