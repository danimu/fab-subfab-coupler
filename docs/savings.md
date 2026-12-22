# Savings accounting

How the *coupler* measures what a sleep level saves. The code is `src/core/savings.cpp`; the overview is in the [root README](../README.md#what-it-saves-and-when-it-saves-nothing).

## The idea

The *coupler* never estimates savings from a model. It asks the *abatement unit* what it has actually used, and compares that with what the unit would have used if it had stayed at FULL.

## The formula

For every medium (fuel, O₂, N₂, water), over one interval:

```
saved = baseline − used

baseline = rate_FULL × duration
used     = totalizer at the end of the interval − totalizer at the start of the interval
```

- **Totalizer:** a counter inside the *abatement unit* that adds up everything it has consumed of one medium since it started (input registers 18–27, one per medium). It only grows. The *coupler* reads it with every status poll.
- **Start and end of the interval:** the totalizer values of the first and the last status sample of the interval. The difference is what the unit used in between, whatever level it ran at.
- **`rate_FULL`:** consumption at FULL per minute (`full_rate` in `coupler.yaml`). It must match `levels.FULL` of the unit simulator.
- **`duration`:** length of the interval in minutes, because the rate is per minute.

The code computes this per poll (difference to the previous sample) and adds the pieces up; the result is the same as one calculation over the whole interval.

## When an interval counts

An interval runs only while the unit is **verified** at a sleep level: the level it actually reports (not the one commanded), our claim held, control loop not frozen, no transition running. It ends when verification is lost, the level changes, or `uptime_s` goes backwards (the unit restarted and its totalizers were reset). The sample that ends an interval adds nothing, so a period that is not verified is never credited. Ramp-down and wake-up are not counted either.

## Worked example

Demo configuration: `job_every_s: 70`, `jitter: 0`, `PM1` takes the first wafer of each job. Times in seconds from the submission of a job, taken from a run of `fab.py` without jitter.

| Time | Event |
|---|---|
| 0.0 | job submitted; the next one follows at 70.0 |
| 33.0 | last gas off (clean step of `PM2`) |
| 35.0 | last chamber idle, the *process tool* announces its idle time: 70.0 − 35.0 + 1.0 setup + 1.5 exchange = 37.5 |
| 48.0 | hold of 15 s elapsed; the gap is 37.5 − 13.0 elapsed − 2.0 tolerance = 22.5, which fits SLEEP2 (3 ramp-down + 4 recovery + 3 margin = 10), so the *coupler* commands SLEEP2 |
| 51.0 | ramp-down done (3 s): SLEEP2 is verified, the interval starts |
| 63.5 | the remaining gap 70.5 − 63.5 = 7.0 is no longer more than recovery + margin (4 + 3 = 7): the *coupler* wakes the unit ahead, the interval ends |

The verified interval is 63.5 − 51.0 = 12.5 s = 0.2083 min. With the demo levels FULL and SLEEP2:

| Medium | FULL per min | SLEEP2 per min | baseline (FULL) | used (totalizer difference) | saved |
|---|---|---|---|---|---|
| fuel (sl) | 18 | 2 | 18 × 0.2083 = 3.75 | 2 × 0.2083 = 0.42 | 3.33 |
| O₂ (sl) | 36 | 4 | 7.50 | 0.83 | 6.67 |
| N₂ (sl) | 20 | 10 | 4.17 | 2.08 | 2.08 |
| water (l) | 10 | 0 | 2.08 | 0 | 2.08 |

The 12.5 s are about 18 % of the 70 s cycle, as in the table of the root README.

## Comparison with a demo run

A run of `scripts/demo.sh` with the shipped configuration (6.5 minutes, three intervals after the trust gate opened) logged:

```
savings interval: 11.8 s at SLEEP2: fuel 3.5 sl, o2 7.1 sl, n2 1.9 sl, water 2.0 l
savings interval: 11.0 s at SLEEP2: fuel 3.3 sl, o2 5.6 sl, n2 1.7 sl, water 1.8 l
savings interval: 12.0 s at SLEEP2: fuel 2.6 sl, o2 6.2 sl, n2 2.0 sl, water 2.0 l
```

The example above is the ideal case. The log is up to about 1.5 s shorter, because the jitter of the step times and the poll period shift the start and end of the interval. The per-medium values scatter around the calculated 3.33 / 6.67 / 2.08 / 2.08 for the reason given below.

## Accuracy

- The poll period (200 ms) moves the start and the end of the interval by up to that much.
- The simulator publishes the totalizers as whole numbers. Over a short interval, each medium can therefore be off by up to one unit; for fuel, 0.42 sl used shows up as 0 or 1. The error does not accumulate, because the differences of consecutive intervals add up exactly.
