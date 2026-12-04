/*
 * s6_probe.h: bench probe for the experimental Spectra 6 waveform path.
 * Built only with -DEPD_S6_LUT_PROBE (see the *-lutprobe envs).
 */
#pragma once

/* Run the probe over serial and halt. Never returns. */
void s6_probe_run(void);
