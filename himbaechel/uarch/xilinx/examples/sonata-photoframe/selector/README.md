# Choosing which placement to route

An outer loop (synthgui's autotune) places one netlist several ways and routes
the one it ranks first.  Routing is the slow, all-or-nothing step, so the
ranking has to predict which placement will route, and route well, from the
placements alone.  This directory is the experiment that chose the ranking,
its recorded results, and the CI entry that repeats it.

The netlist is `../legend64_sonata.json.gz` (the legend64 photo-frame SoC on
the Sonata, xc7a50tcsg324-1; see `../README.md`): big enough to be congested,
small enough to route in minutes when the placement is good.

## The two rankings

Each candidate is placed with `-o place-metrics`, whose `fom:` line carries
the figures below (common/place/place_fom.h).

- **estimate**: the post-placement Fmax estimate alone, highest first.  What
  autotune ranked by before.
- **FOM** (`common/place/fom_rank.h`, the same rules as synthgui's autotune): lower `hot` (the share of
  cells in tiles whose RUDY routing demand exceeds 300) wins, then lower
  `over250` (demand above 250 per placed cell), each only when the two differ
  by more than 0.1 point and 10% (hot) or 0.5 and 10% (over250); then lower
  `turn` (the total turning of the worst paths, in half-turns) beyond 10%;
  then the higher estimate.

## The candidates

`candidates.txt`: four static-placer configurations and two HeAP ones, each at
seeds 1, 2 and 3.  The two `sd_` candidates are the same configurations with
placer1's directed moves (`-o sa-directed=on`) and are compared with their base,
not ranked with the six.

| name | flags |
|---|---|
| ci | `--placer static -o static-legaliser=window -o static-refine=dp` |
| s_dpsa | as ci, `-o static-refine=dp+sa` |
| s_dpsa_pm | as s_dpsa, `-o physopt-move=40,5` |
| t_w20 | as ci, `-o static-timing-weight=20` |
| h_board | `--placer heap --placer-heap-timingweight 100 --placer-heap-congestion-spread` (the board build's) |
| h_cs | `--placer heap --placer-heap-congestion-spread` |

## Results (recorded 10 Dec 2026)

Every candidate placed and routed (`run.sh NEXTPNR SEED OUT all`), router2
cut off after 45 minutes.  All 24 runs are in `results.tsv`;
`rank --recorded .` prints them and checks that the ranking still makes the
picks in `picks.txt`.

| seed | FOM ranking picks | estimate ranking picks | best routed |
|---|---|---|---|
| 1 | s_dpsa: **40.03 MHz** | h_board: not routed (97 847 wires overused) | s_dpsa and s_dpsa_pm, 40.03 MHz |
| 2 | s_dpsa_pm: **38.90 MHz** | h_board: not routed (45 765 overused) | s_dpsa_pm, 38.90 MHz |
| 3 | s_dpsa_pm: not routed (984 overused) | the same | none routed in 45 min |

- The FOM ranking's pick routed on two seeds of three, and was the best routed
  candidate of both.  The estimate's pick routed on none.
- The estimate does not see congestion.  The HeAP layouts have 4-10% of their
  cells in tiles over demand 300 and none routed, yet h_board has the highest
  estimate on seeds 1 and 2.  Every candidate that routed was under 0.05% hot.
- Seed 3 shows a weak spot.  s_dpsa and s_dpsa_pm tie on hot and over250
  (0.30, 0.79), so turning decides, and it picked s_dpsa_pm (984 overused at
  the cut-off) over s_dpsa (32).  Turning is a coarse tie-break when the
  congestion figures are equal.
- On seed 1, s_dpsa and s_dpsa_pm are the same layout (the physical-
  optimisation moves found nothing to take).  A tie goes to the candidate
  listed first in `candidates.txt`.

### Directed moves

| base | seed | estimate (MHz) | hot % | turning | routed |
|---|---|---|---|---|---|
| s_dpsa | 1 | 48.57 → 51.67 | 0.00 → 0.03 | 10.86 → 6.76 | 40.03 → **43.81 MHz** |
| s_dpsa | 2 | 46.48 → 51.65 | 0.00 → 0.04 | 12.46 → 9.12 | 38.00 → **38.95 MHz** |
| s_dpsa | 3 | 46.31 → 51.66 | 0.30 → 0.21 | 11.71 → 9.26 | 32 → 1 099 overused (worse) |
| h_board | 1 | 52.77 → 49.76 | 10.25 → 8.25 | 7.96 → 10.27 | not routed either way |
| h_board | 2 | 50.48 → 53.10 | 6.46 → 4.16 | 6.70 → 9.55 | not routed either way |
| h_board | 3 | 49.20 → 50.95 | 4.21 → 3.81 | 5.79 → 5.39 | not routed either way |

On the static placer the directed moves raise the estimate by 3-5 MHz and
lower turning on every seed, and the routed Fmax rises on the two seeds that
route.  After HeAP they lower hot% but the layouts still do not route: the
moves serve timing and carry no congestion term.  With the sd_ candidates
ranked too, the FOM ranking picks sd_s_dpsa on all three seeds (43.81 and
38.95 MHz on seeds 1 and 2).

How it was run: nextpnr from this branch with the directed moves
(c6bb6c18), `--threads 4`, four runs at a time on a 24-thread desktop.  A
static placement takes 2.5-5 minutes, a HeAP one 6-10; a route that converges
takes 3-11.

## Repeating it

    ./run.sh /path/to/nextpnr-himbaechel SEED OUT          # place all eight, route the picks
    ./run.sh /path/to/nextpnr-himbaechel SEED OUT all      # route every candidate, as recorded
    ROUTE_TIMEOUT=20m ./run.sh ...                         # a shorter cut-off
    c++ -std=c++17 -O2 -I../../../../../../common/place rank.cc -o rank
    ./rank --recorded .                                    # the recorded table and picks

The ranking is C++ only (`rank.cc` on `common/place/fom_rank.h`); nothing in
it, or in `run.sh`, needs Python.  `run.sh` builds `rank` and ends with
`rank --check OUT SEED .`: the table, both picks and how
they routed beside the recorded ones, and the directed-move comparison.  It
fails if the FOM ranking's pick routed worse than the estimate's (routed beats
not routed; then higher Fmax; then fewer overused wires at the cut-off).

## In CI

`.github/workflows/demos.yml` has two checks:

- **selector / recorded**, on every pull request, seconds: builds `rank` and
  runs `rank --recorded`.
  It fails if a change to the ranking rules or to `results.tsv` changes the
  picks without `picks.txt` changing with it.
- **selector-s1, -s2, -s3**, manual entries (workflow_dispatch with `manual`
  ticked), about three to four hours each on a hosted runner:
  `run.sh ./build/nextpnr-himbaechel SEED out` with this PR's build.  Placement
  is not bit-identical across compilers and machines, so the check is the
  claim, not the numbers: the FOM ranking's pick must route at least as well
  as the estimate ranking's.  The recorded figures are printed beside the
  new ones.
