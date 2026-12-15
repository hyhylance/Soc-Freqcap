/* Pure helpers: confidence and caps, not a second frequency writer. */
#ifndef SF_DAILY_ENERGY_H
#define SF_DAILY_ENERGY_H

#define SF_SENSOR_MS 5000L
#define SF_SESSION_GAP_MS 8000L
#define SF_INTERACTIVE_MS 1500L

static inline uint64_t energy_hash_word(uint64_t h, uint64_t value) {
  for (int i = 0; i < 8; i++, value >>= 8) h = (h ^ (value & 255)) * UINT64_C(1099511628211);
  return h;
}

static inline int energy_demand(int avg, int weighted, int peak, int psi) {
  if (avg < 0) return -1;
  int demand = weighted > avg ? weighted : avg;
  /* A saturated UI thread must not disappear in the system average. */
  if (peak >= 85 && demand < 60) demand = 60;
  (void)psi; /* PSI uses independent thresholds, not the CPU-percent scale. */
  return demand;
}

static inline int energy_sample_gap(long previous, long now) {
  return previous > 0 && (now <= previous || now - previous > SF_SESSION_GAP_MS);
}

static inline int energy_learn_delta(int thermal, int pressure_pct, int trusted_cool) {
  /* Heat can justify caution, but not an automatic lower cap while work queues.
   * Current and discharge rate alone say nothing about energy per task. */
  if (pressure_pct >= 20) return thermal > 0 ? 0 : -24;
  if (thermal > 0) return thermal;
  return trusted_cool ? -12 : 0;
}

static inline int energy_allow_relief(int active, int smart, int screen_on, int charging,
                               int hot, int low, int pressure) {
  return active && smart && screen_on && !charging && !hot && !low && pressure;
}

static inline long energy_relief_target(long soft, long hard, int safe) {
  return safe && soft > 0 && hard > soft ? hard : soft;
}

/* Integral of sampled battery discharge. mW * ms / 1000 = mJ.
 * Invalid samples break the integral; never fill gaps with zero or stale data. */
struct energy_window {
  long stamp, power, covered_ms, peak_sample_gap;
  uint64_t mj;
};
static inline void energy_window_update(struct energy_window *w, long now, long mw) {
  if (w->stamp > 0 && now > w->stamp && now - w->stamp <= 2 * SF_SENSOR_MS &&
      w->power >= 0 && mw >= 0) {
    long dt = now - w->stamp;
    w->mj += (uint64_t)(w->power + mw) * (uint64_t)dt / 2000;
    w->covered_ms += dt;
    if (dt > w->peak_sample_gap) w->peak_sample_gap = dt;
  }
  w->stamp = now;
  w->power = mw;
}
#endif
