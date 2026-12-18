# To do

The working checklist. Designs behind these items are in [`design.md`](design.md), run history in [`runs.md`](runs.md), the real-game plan in [`integration.md`](integration.md). When something is built, tick it here and describe it in `docs/`. The ninth run is a testbed: work is judged by whether it belongs in the next run ([`design.md`](design.md) section 10).

## Now

Training from the ninth run's best (320,000) stopped improving: every run from it got worse against it, and the search barely beats itself with more budget (1,024 simulations against 64: 60%), so self-play's targets carry little over the raw network ([`runs.md`](runs.md), "From 320,000"). One cause measured: transpositions, 21–54% of a search's nodes.

- [x] **Transpositions** built ([`design.md`](design.md) section 11): `Game::positionHash()` with its property tests, `SearchConfig::transpositions` (`--transpositions`), off by default
- [ ] **Measure them:** `searches.py --transpositions on off` at 64, 256 and 1,024 simulations (depth, then results); then the scaling matches with them on (`--side-simulations 256 64 --transpositions on`)
  - [x] `pe.search_positions`: repeats per search measured
  - [ ] measured as in section 11: repeats with it on, depth and turns reached (`searches.py`, on against off), then the scaling matches (256 and 1,024 against 64)
  - [ ] if more budget then buys strength: a controlled run from 320,000 with it in self-play
- [x] **The run's defaults (2026-11-29), from `runs/followlatest`, the first run to improve on 320,000 for long** (gates 340,000 to 348,000 passed 58–46, 63–43, 64–40): `--turn-search 8 --replies likely --transpositions on --evaluations 128 --self-play latest --value-lambda 1 --crazy-games 32`, with the learning rate at 5e-5 and full fog (now where the step-based schedules put a trained network). Turn search 0 had hurt as self-play's target; 8 with transpositions, after the rebuild, didn't
- [ ] **`runs/crazypool`** (branched 2026-12-06 from followlatest's 436,000; Crazy in the pool, `--map-sizes 11 14`): gate 440,000 passed 64–29, anchor against 436,000 61%, Crazy anchor 54% (followlatest 42–44%). Next: `versus` its best against followlatest's at gate conditions; Crazy is 7% of the buffer and costs about a third of the training rate (`--pool-crazy-parallel`)
- [ ] **Per-size measures:** gates, losses on fresh games, game length and decided share by map size, so 11×11 is seen to hold while 14×14 learns; the Crazy anchor's 60-turn limit is near 14×14's 90th percentile (53 turns)
- [ ] **Learning-rate controller** (discussed 2026-12-02): first log the drift ratio (net weight movement over path length) and successive-gradient dot products, then an advisory `--lr-control advise` from the rating slope, cooldown and undo
- [ ] **Which of them did it:** the self-play network (latest), turn search 8 with transpositions, λ 1: controlled runs from 320,000, one change each; and keep tracking a captured village's value (`stocknavalon.diagnose`)
- [ ] **Self-play speed** (data is the bottleneck, notes/runs.md "Network size"): self-play's time is CPU 40%, GPU 47%, waiting for the GPU lock 13%. The CPU side is profiled (`profile.h`; left: new nodes ~30%, mostly the game copy; encoding ~24%; tree reuse ~150 µs a call)
  - [ ] a third self-play session, or fetching results without waiting, so the GPU is never idle while a batch is prepared
  - [ ] a small, cheap network for quick searches (half the decisions, never recorded), the main network for full ones
  - [ ] matches on two sessions (`match(sessions=2)`) where nothing else shares the GPU (searches.py, versus); slower during a run
- [ ] **Controlled experiments:** short runs at fixed compute, A against B (`--init`, `--no-promote`, `--stop-after-gates`). Queued:
  - [ ] the value share with λ targets
  - [ ] auto-heal at End Turn off in training (the data says it's minor: damaged units are idle 16–18% of turns, healthy ones 18–23%)
  - [ ] the side-head loss weights, by held-out value loss
  - [ ] network size again with a bigger buffer, once there's much more data (128×10 was no better than 64×6)

## Decisions for the next run ([`design.md`](design.md) section 10)

- [ ] **Gating:** now threshold 0.5 against 3 past bests (`--gate-opponents`); the alternative is no gates (KataGo plays the latest network). Measure gate noise first: the best network against itself on different map sets (`versus --seed`). Optional: SPRT to stop gate matches early.
- [ ] **Value targets:** λ-return from the start, its source decided by measurement (the training network's raw values, reanalysed, now; self-play's recorded search values; MuZero's Reanalyse, about 64× the cost)
- [ ] **The search to train with:** settled before the restart and trained with from the start: command search with transpositions if section 11 pays off; turn-level or localized search only once it beats that
- [ ] **Network size:** small for now (no gain from 128×10 at this data rate, and self-play would be about 3× slower); revisit with much more data
- [ ] **Generality:** what drives the restart (more players, larger maps); new code avoids assuming two players or 11×11 maps

## The real game ([`integration.md`](integration.md))

The oracle runs the real game's rules; mirrored games and matches against Crazy check ours command by command (docs/oracle.md).

- [ ] the Cloak the real game showed and ours hid: the next mirrored batch stops at it
- [x] `--crazy-games` inside a training run: the anchor, paired games, sizes from `--map-sizes`, `--no-handicap` in the tool
- [x] Crazy games as training data: records keep the real map and the outcomes the real game fixed (`fixedMap`, `RecordedMove::forced`, `revealed`), `completeRecord` fills targets for every game; Crazy as permanent pool opponents (`--pool-crazy`)
- [ ] rules differences in Crazy pool games are dropped and counted (2 in 601 so far): hand the saved states (`runs/crazypool/crazy/`) to the engine session
- [ ] a few games in the real app with the same seeds, to confirm the headless matches play the same way
- [ ] map comparison (integration.md phase 2) and games at scale with every rule covered (phase 4)

## Training, later

- [ ] **Peace treaties back on, as a rules curriculum** like fog: off at first, then a growing share of games with treaties (records already keep the setting per game), once the bot wins games reliably. Measure the churn (treaty breaks per player-turn). Needed for more than two players. If it churns: an input for what a break would cost now.
- [ ] **Forced openings** ([`design.md`](design.md), "Forced openings"): built in matches (`searches.py --plan`); the bridge rush lost from turn 0 (29%), naval even, but once ahead on continents the bot stalls. Next: `searches.py --plan convert none --plan-when-ahead 0.5 --plan-turns 10 --map-types continents`, judged by the "once ahead" lines; if it converts better, the plan library in self-play
- [ ] **Varied starting positions** ([`design.md`](design.md), "Varied starting positions"): games forked from positions in recent games (including where one side's value fell below −0.5) or started after a forced opening plan
- [ ] **Tune the search's settings by play** (once the network is more mature): an SPSA tuner for the tie-breaks and similar settings
- [ ] **A loop that can use more hardware:** several self-play workers feeding one trainer on its own GPU, when the hardware is there; self-play already runs in its own process (`worker.py`). One evaluation server per network shared by every search in a process (KataGo's; the general form of `crazy.Batcher`) once GPU sharing is the measured bottleneck
- [ ] **Opponent styles and gifts** (`--style`, `--gift-turn`; docs/stockNavalon.md "Styles"): a styled knight side gets Chivalry and builds knights, but lost 7 of 8 at 16 simulations: the network can't play knights it never trained with. Untested on the GPU. Style games in self-play are built (below). Still open: into the opponent pool: a share of pool games with the opponent styled, its unit and strength drawn per pair, PFSP over (unit, strength band) so styles that beat the network come up most; each pair's style kept with the game for the per-style results. Ports on waterworld the same way (the port's tech path, or a port unit)

## Search, later

- [ ] **Planning turns ahead** ([`design.md`](design.md) section 9): turn search is built (`SearchConfig::turnSearch`) but even with command search at 512 evaluations and worse as self-play's target. Retest after transpositions, and once the value is better
  - [ ] explore localization: focused local search around villages, ruins, cities and contact points, and learned focus (unit intents)
  - [ ] retest discrepancy replies and the π̄ backup once the policy is stronger or budgets larger
  - [ ] stop sampling new turns when the budget is nearly spent (commandVisits 8 and 1000 overspent about 15%)
- [ ] **Stage 2 search:** one shared tree with observation branching, and the particle filter between turns (ISMCTS-style, so scouting gets its value: the bot ends turns with units that could have scouted, 5–11% of turns)
- [ ] **Several worlds per search:** one sequential halving per game, shared by its trees, values and the policy target averaged per world; today each tree halves on its own and pooling by visits weighs a move by the worlds where it looks best (inflating End Turn; `stocknavalon.play`'s 4 worlds; self-play and gates use 1)
- [ ] **Tree reuse across turns,** fog-free (the opponent's reply is in the tree too)

## Generality and the belief model

- [ ] **More than two players** ([`design.md`](design.md), "Treaties, and more than two players"): a value per seat, placement targets, mixed-seat gates, a horizon over several players' turns; then treaties in multiplayer, by curriculum, with the opponent pool from the start
- [ ] **Lighthouse finders past 1v1:** a found lighthouse shows each finder by tribe, not who they are (GAME.md section 14). In 1v1 that's exact: any finder besides you is the opponent. With more players: the encoding's "other finder" plane says only that someone else found it (a per-opponent plane would need to share the shown tribes among the opponents who could be them), tribe inference applies unexplained tribes only with one unmet opponent (as climates), and determinization (two players only now) would have to share each shown tribe's finds among the players who could be that tribe, consistently with their sampled tribes.
- [ ] **Determinization:** more than two players; repair (city connections, unit caps); fewer rejections (draw parts within the remaining score budget: about 60% rejected with the prior, mostly on turn 0); faster (a fresh map is generated for every draw); enemy cities with no evidence and fogged city levels, from a city head
- [ ] **Memory of enemy units seen before** (an encoding change, so for a restart): the input is the current view only, so a unit seen last turn that moved into fog is forgotten. Add the last-seen enemy units to the view and encoding (type, tile, turns since seen), so the beliefs can place them
- [ ] **Surprise attacks, measured:** over held-out games, each city captured or unit killed by a unit hidden at the start of that turn: seen before or not, and the probability the beliefs gave a hidden unit on or near its real tile; hidden-unit placement calibration per tile, especially on enemy cities and near own cities
- [ ] **Beliefs:** which belief heads make the opponent look weaker in sampled worlds (0.17 worse for it than in the real game); learned beliefs against the fixed priors (calibration, accuracy, rejection rate, strength in a match)
- [ ] **Tribe inference:** measure against stronger opponents (the measurements are against the random bot); tighten later turns by tracking where each unit could be; units or buildings a tribe couldn't have yet
- [ ] **Export the model** (TorchScript or ONNX) to run inside C++ for play without Python

## Experiments

- [ ] **Results by map type:** decided %, game length and gate results per type, to see whether water maps lag; and whether ports come earlier on water maps now that bridges can't cross the sea
- [ ] **The stars and income heads:** whether they help (the held-out value in the opening, and where the bot builds)
- [ ] **Decided games:** destroys and disband-retrain cycles per game, and game length in decided positions, since the tie-breaks
- [ ] **Normalizing instead of augmenting:** transform every position so the player's own capital is in one fixed region
- [ ] **Count heads:** compare the current heads with fixed-width buckets, a single negative binomial, and exact integers for stars, by held-out log-likelihood and how realistic determinized samples are

## Done

Details in `docs/` and [`runs.md`](runs.md).

- Training: wins-only value with cut-off games valued by their final search value; side heads; EMA weights, gates against several past bests and anchors; the fog schedule run to 100%; network beliefs; handicap and catch-up games; the opponent pool, prioritized (`--pool-weighting pfsp`); the λ-return value target with reanalysis; gate games trained on the better side's moves; NaN guards; a held-out set kept across encoding changes, with a bias measure; a rating from all matches; `--init`, `--no-promote`, `--stop-after-gates`
- Search: Gumbel at the root (default); first-play urgency; tree reuse within a turn; exploration candidates; tie-breaks for decided games; the horizon cutoff removed; an evaluation cache; turn search with likely and discrepancy replies; per-side settings in matches
- Speed: float16 inference, thread pools for self-play's CPU work, the CPU profile and its fixes (fingerprint, legal-move updates), opponent-pool games on two sessions, self-play in its own process, self-play's time split in the status line
- Encoding: map type, cities in danger (reach and lethal planes), handicap globals, shore and bridges
- Rules: every fix gets a `RuleVersions` number, and records replay as they were played (`GameRecord::replaysLegally`); the fixes from mirrored and Crazy games are in integration.md section 7
- Real game: the oracle, mirrored games, Crazy matches (`stocknavalon.crazy`, `--crazy-games`, `stocknavalon.play --crazy`)
- Tools: `versus`, `searches.py`, `stocknavalon.diagnose`, `stocknavalon.offline`, `stocknavalon.losses`, `stocknavalon.play --explain` and `--turn-search`, `pe.search` with leaf breakdowns, one shared move search (`moveSearch.h`), search and self-play settings as objects (`pe.SearchConfig`, `pe.SelfPlayConfig`, `stocknavalon/settings.py`)

## Open questions

- **The score formula:** verify the mid-game rules against real games (the oracle can now).
- **The goal:** a strong bot under a time limit per move, or mainly a research platform? (Online play and human replays are out of scope: integration.md.)
- **Compute:** this machine (Apple Silicon) for now; anything more decides network size and self-play volume.

## Exploration beyond self-play (notes/runs.md, 2026-12-05)

- [x] **Style games** (built 2026-12-08): 10% style mirrors and 5% one side styled, toward a unit drawn by 1 − its share of the armies' spending, the style a network input (encoding version 20; the ban and gift inputs dropped, older networks loading without their columns). Replaced, the same day, one-sided ban games (mix unchanged overnight), gift games (a free unit isn't used: Oumaji trained a rider in only 55% of games, archers 57% of their units) and symmetric ban games (undirected: the bot falls back on its next favourite). Prompted by a live game where a human knight chain took the bot's evaluation from 2% to 92%. Naval styles (2026-12-09): a `--style rammer` match side researched the techs but built no Port, the style rewarding nothing between; now a Port and Rafts count on the way, and boats are drawn too (never on Drylands). Strategy styles (2026-12-09, encoding version 21): expansion and economy, drawn beside the units, after the bot kept to all-out aggression, never having met defence, economy or expansion. A first check: `searches.py --style expansion:0.3 none` against the plain bot; if expanding loses badly, aggression is right at 11×11. Matches (2026-12-09, 128 evaluations): expansion and economy at strength 0.3 to 3 left play unchanged and cost games (40–56%), while a human easily out-expands the bot: the nudge sees about a turn, expanding pays over many. So strategy styles now train through the value target too (`--style-value-weight` 0.3, AlphaStar's pseudo-rewards; 2026-12-10); restart with `--style-strategy-weight` back at 1. Next: watch "tiles at the end" for the strategy sides, "styled sides fielding their unit" (if low, raise `--style-strength`), the "mirror" and "styled" fresh losses, and whether "armies" moves. Open question: whether riders need search depth the bot lacks (a `--style rider` side at 128 against 1,024 evaluations, with a plain control)

- [x] **Exploiter, plain:** from main, trained only against frozen main (`--pool-share 1`, one pool network): no exploit in ~4,000 steps; it lost strength instead (42–47% against main). Needs a source of new directions to be worth more compute
- [x] **Conversion threat in the inputs** (2026-12-11, encoding version 22): in a live game the bot walked its giant next to a mind bender and lost it (its search at 128 simulations ranked three squares next to the mind bender first; the conversion was the policy's 5th reply at 9.7%, so likely-first replies never played it). The threat inputs counted a converter as 0 damage, so the lethal plane showed the giant safe; now twice the unit's HP. Self-play itself (400 held-out games): giants are common (1,133 super units), a convertible giant is converted in 88% of turns, and converting shows no clear effect on who wins, so self-play teaches that a giant is expendable. Open: forcing replies (captures, kills, conversions) first in turn search, or a lower `commandVisits`, against such blunders; why three super units a game
- [x] **Style entries in the opponent pool** (2026-12-11): one-sided style games became pool entries, one per style (the current network playing it, both sides training), drawn by PFSP with the earlier networks and Crazy (weight floor 0.05); `--style-share` gone, `--pool-share` 0.35. Prompted by one-sided results: rammer- and scout-styled sides beat the plain bot 65–67%, rider-styled 35% (it plays riders badly, so it never meets good rider play). Watch the pool's "hardest" entries
- [ ] **Turn search with end-of-turn options** (designed and built 2026-12-12, `--turn-ends`, notes/design.md section 12; to measure: against the current search, and against Crazy at full strength, at `--turn-search` 2, 4 and 8): ends of turn found by sampled lines become options at every node of their turn, priced by a share of their command's prior (k/`commandVisits`, split by the lines' geometric-mean prior), so promising turns are searched into the opponent's reply and replies are compared from the opponent's side. Build as a mode, compare at equal evaluations, check the giant's position
- [x] **Mirrors by how badly the network plays each style** (2026-12-16): the reverse of the pool's PFSP, from the same per-style results (the current network's win rate against the style's entry, squared, a unit's times 1 − its spending share, capped at a quarter of mirrors). Prompted by expansion: in the user's games they held 2.4 cities by turn 6 and 3.4 by turn 10 against the bot's 1.4 and 1.9 in self-play (expansion-styled sides no faster, 1.3 at turn 6), opening with warriors on turn 0 and riders where it trains later and mostly archers; expansion mirrors were 1.5% of games, a strategy being one entry beside about 15 units. Watch the mirrors' share for expansion and economy, and cities by turn 6 and 10
- [ ] **ISMCTS, shelved 2026-12-18** (planned 2026-12-17, notes/design.md section 2 "The plan"; step 1 built the same day, `--ismcts on|off` per side, `--guesses` pool: to measure against the current search at equal evaluations with `--samples` 2–4, transpositions on for both, and against Crazy; measured 2026-12-18: 45% at horizon 3, 26% at horizon 0, its values optimistic from evaluating each node in one guess only. Step 1b, an evaluation per distinct network input, built and measured 2026-12-18 (no help); step 1c, priors doubted where guesses disagree, 26%: shelved, code off by default. To come back with: four trees of 128 against one of 512 with the current search (`--samples` per side), notes/design.md section 2): one tree, a determinization per simulation, availability counts, on top of turn search; then batching with virtual loss and a view cache; branching on observations deferred (no hand-picked classes)
- [ ] **Faster single-game search** (on hold, 2026-12-13): with one game (live, the terminal game, Crazy matches and pool games, anchors) each sample's tree has one position waiting at a time, so every network call is 1–2 positions and a 512-evaluation search is hundreds of GPU round trips. Several simulations in flight per tree with virtual loss would batch 8–16 per call (several times faster, slightly worse choices at the same budget); front-loading a turn's budget onto its first decision helps less. Prompted by 512-evaluation self-play looking stronger in a live game, but slow to move
- [ ] **Exploiter from scratch, with a novelty bonus** (planned 2026-12-11, on hold): random weights (every snapshot is archer-biased), trained against frozen main. A side's profile is its army mix (share of spending per unit) and the techs it researched; novelty = the mean of the total-variation distance from main's army mix and the mean per-tech difference from main's research frequencies, in [0, 1], main's reference averaged once from its recent ordinary games and saved with the run. The exploiter's value target: (1 − w) × result + w × (2 × novelty − 1), w 0.3, as the style term. Against a strong main it would lose nearly every game at first (no signal), so its opponents are main's snapshots, weighted by x(1 − x) of its win rate (a new `--pool-weighting var`, AlphaStar's main exploiters falling back on past mains), gates off, Crazy off. Status: its win rate against current main and its mean novelty. Measures "how long until main is exploitable, playing differently"
- [ ] **If revisited:** seeded exploiters (styles, gifts) or NeuPL-style conditioning (one network, members trained against different opponent mixes); a design in `design.md` first

