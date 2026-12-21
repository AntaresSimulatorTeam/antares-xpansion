# Migrate the multi-solver interface to OR-Tools MathOpt

## Status

Proposed. Prerequisite of phase 1 of [023] (retire Xpansion and extract Benders).

## Context

### Today

`src/cpp/multisolver_interface` (about 6,500 lines) is a solver abstraction written in-house:

- `SolverAbstract`: 69 virtual methods with a C-style, raw-pointer API (`get_obj(double*, first, last)`, row types
  as `char`, and so on).
- Three backends written by hand: Clp and Cbc (Coin-OR, pinned in `vcpkg.json` "to avoid change in results"), and
  Xpress (loaded at runtime through a custom loader, `environment.cc`).
- Each new solver means a new backend of about 1,000 lines plus its tests.

Who uses it, outside the interface itself:

| Consumer | Files | Destination in [023] |
| --- | --- | --- |
| `benders/benders_core`, `benders_mpi`, `benders_by_batch`, `plugins` | ~35 | Benders repository |
| `benders/merge_mps`, `merge_master_mps` | ~5 | Benders repository |
| `sensitivity` | ~9 | Tooling on top of Benders |
| `lpnamer/model`, `lpnamer/problem_modifier`, `lpnamer/main` | ~13 | Retired (replaced by GEMS problems in Simulator) |
| `presolve`, `exe/presolve`, `exe/full_run` | ~4 | Benders or tooling, to decide in [023] (this ADR proposes tooling) |

Some features are used only by LPNamer and presolve, and only Xpress implements them. These are the presolve maps
(`mark_indices_to_keep_presolve`, `presolve_only`, `get_presolve_map`), LP reading (`read_prob_lp`), `clone`,
`add_name`, `set_algorithm` and `set_optimality_gap`. Benders does not call them. `write_prob_lp` is also used by
`merge_mps`. LPNamer and presolve pass problems to Benders as files on disk (MPS files in `lp/`, see
`exe/full_run/main.cpp`), never as solver objects in memory.

### Proof of concept

`Benders_decomposition` (79 commits since 2026-11-25) ports the Benders core onto OR-Tools MathOpt 9.15:

- `SolverMathOpt` (about 1,500 lines) copies the `SolverAbstract` interface onto a `math_opt::Model`: MPS read and
  write, row and column access, modification, LP and MIP solve, basis and warm start. It returns vectors instead of
  raw pointers.
- It runs sequential and MPI Benders, and has the micro-iterations plugin and the row extractor.
- The master and the subproblems choose their solvers separately. It checks solver capabilities (`SolvesMip`,
  `GivesDualsAndBasis`).

What the POC does not show yet:

- Presolve maps, LP-format I/O, `clone`, `set_algorithm` and `set_optimality_gap`.
- The Gurobi and Xpress backends, which load at runtime, are not tested (see `wiki/solvers/mathopt-solver.md`).
- Every solve calls `math_opt::Solve`, which copies the whole model into a new solver. There is no incremental
  solver.
- No head-to-head benchmark against Xpansion. The benchmark scripts are on branch `feature/solver-benchmark`.
- It builds against the official OR-Tools 9.15, not or-tools-rte.

### Ecosystem facts that shape the plan

- **Antares Simulator will move to or-tools v9.15-rte.** Xpansion links Simulator as a library, so both must use the
  same OR-Tools. Xpansion can move to 9.15-rte only together with a Simulator release built on it: both pins in
  `antares-version.json` change together.
  - Today both repos are on 9.13-rte1.3. The local Simulator clone (not fetched) shows no 9.15 work yet, so the target
    Simulator version is to be confirmed.
- MathOpt 9.15 provides the backends we need and the file I/O:
  - Backends: HiGHS, SCIP, PDLP, GLPK, and Xpress (loaded at runtime). These are the backends of the local 9.13-rte1.3
    install; the 9.15-rte release still has to be checked.
  - File I/O: MPS reading and writing, and LP reading and writing (`ModelProtoToLp`, `ModelProtoFromLp` in
    `ortools/math_opt/io`). So `merge_mps` can write LP files without the legacy backends.
- Simulator already uses MathOpt for quadratic problems (`ortools_quadratic_wrapper.cpp`).
- **MathOpt has no Clp or Cbc backend.** Moving away from the default `Cbc` changes the results: iteration counts,
  and the optimal solution picked in degenerate cases.
- AntaREST (`xpansion_model.py`) and antares_craft (`XpansionSolver`) accept only `Cbc`, `Coin` and `Xpress` for the
  `solver` setting. A new value is rejected until both accept it.
- In [023], phases 1 to 3 change no behaviour. In phase 4, Simulator loads Benders dynamically, in its own process.

## Decision

1. **Finish the whole migration (stages A to E) in the Xpansion repository before phase 1 of [023].** The Benders
   module that phase 1 extracts already has its final solver layer:
   - MathOpt only, with an interface narrowed to what Benders uses.
   - One external solver dependency: or-tools v9.15-rte.

   The one behaviour change (the default solver) therefore ships before the extraction, which keeps [023]'s promise
   that phases 1 to 3 change nothing.
2. **Replace step by step, don't transplant the POC.** MathOpt comes in as one more `SolverAbstract` backend,
   `SolverMathOpt`, with its code ported from the POC in small slices. The POC does not become the Benders
   repository, for three reasons:
   - [023] asks to keep the git history.
   - The POC lacks by-batch, outer loop, merge, sensitivity and resume.
   - Swapping the code base in one go cannot be reviewed.

   The POC stays the reference implementation and the benchmark harness.
3. **Migrate only what goes to the Benders repository.** LPNamer and presolve keep the legacy backends. They move to a
   frozen, Xpansion-only `legacy_solvers` library *before* stage E, so that narrowing the interface does not have to
   carry their Xpress-only features. They meet Benders only through MPS files, so the two solver stacks never share
   an object. This proposes keeping presolve in Xpansion tooling, which settles that line of the [023] inventory.
4. **Use one OR-Tools for the whole platform: v9.15-rte.** Xpansion moves its Simulator and OR-Tools pins together
   (A0) before any MathOpt code lands. The POC already targets 9.15, so code ports without API changes, and phase 4
   loads a single OR-Tools into Simulator's process.
5. **Find out early whether the migration is worth doing.** Because the gate now stands in front of the extraction, a
   failure would delay [023]. So the benchmark runs first, on the POC against Xpansion, before stage B (stage A1).
   The full gate (G1) confirms it later on the integrated code.
6. **Keep the interface frozen while two backends coexist, then narrow it.** Stages B to D leave the 60+ call sites
   alone. Stage E changes the interface after D has removed the legacy backends from the Benders code.
7. **Keep the user-facing solver names stable until Web and craft follow.** The opt-in goes through the Benders
   options file (`SOLVER_NAME`). `settings.ini` gets `HiGHS` only after AntaREST and craft accept it (D0, then D1).

### Sequence

```mermaid
flowchart LR
    SIM["Simulator release<br/>on or-tools v9.15-rte"] --> A0["A0<br/>bump Simulator + OR-Tools pins"]
    A1["A1<br/>early benchmark<br/>POC vs Xpansion"] --> A2
    A0 --> A2["A2, A3<br/>build + test harness"]
    A2 --> B["Stage B<br/>SolverMathOpt adapter<br/>6 slices"]
    B --> C["Stage C<br/>opt-in end to end"]
    C --> G{"Gate G1"}
    G -- pass --> D["Stage D<br/>default switch, legacy_solvers split,<br/>Coin-OR out of Benders"]
    G -- fail --> FIX["Fix (C4 incremental solver...)<br/>extraction waits"]
    FIX --> G
    D --> E["Stage E<br/>narrow and modernise<br/>the Benders solver API"]
    E --> P1["[023] Phase 1<br/>standalone module"]
    P1 --> P2["[023] Phase 2<br/>registry port<br/>depends on or-tools v9.15-rte"]
    P2 --> P3["[023] Phase 3<br/>own repository"]
    P3 --> P4["[023] Phase 4<br/>Simulator loads Benders<br/>same or-tools v9.15-rte"]
```

| Step | Solver layer at that point | Behaviour change |
| --- | --- | --- |
| A0 | Legacy backends, now on or-tools v9.15-rte through the Simulator pin | Only what the Simulator bump brings |
| Stages A to C | Legacy backends plus `SolverMathOpt`, opt-in | None |
| Stage D | MathOpt by default. Legacy backends only in `legacy_solvers` (LPNamer, presolve) | **Yes, in its own Xpansion release (D1)** |
| Stage E | Benders solver API narrowed and modernised, MathOpt only | None, except opt-in features (E5) |
| [023] phases 1 to 3 | Moved as is | None |
| [023] phase 4 | Simulator and Benders share or-tools v9.15-rte | Simulator side only |

### Pull-request plan

Rules for every PR:

- **One concern per PR.** Aim for at most about 400 changed lines of production code. Tests and reference data go in
  separate commits.
- **Moves are pure.** `git mv` plus include-path fixes, never mixed with logic.
- **CI stays green** and the default behaviour stays unchanged until D1.
- **The parametrised `tests/cpp/solvers_interface` suite is the contract for stages B to D.** It already loops over
  `factory.get_solvers_list()`. A slice is done when its Catch2 tags pass for the MathOpt backends. In stage E, the
  Benders unit tests and end-to-end tests are the contract.
- **Each stage-B PR names the POC commit it ports.** For example: `50f1fb6` SolverMathOpt, `200b11b` row
  operations, `3a42dc3` SolverRowExtractor.
- **Stacked PRs are fine in stages B and E.**

**Stage A: prerequisites and groundwork.** No change for users.

| PR | Content | Depends on | Size |
| --- | --- | --- | --- |
| A0 | Bump `antares-version.json` to the Simulator release built on or-tools v9.15-rte, and set `or-tools-rte` to the matching tag. Fix any build break. No MathOpt code yet. | Simulator release | S |
| A1 | Not shipped: run the POC benchmark (`feature/solver-benchmark`) against Xpansion's Cbc/Clp and Xpress on the agreed studies. Go or no-go before investing in stage B. | - | M |
| A2 | Link OR-Tools MathOpt into the `solvers` target behind CMake option `XPANSION_MATHOPT` (default OFF), with a CI job that sets it ON. | A0 | S |
| A3 | Tag the backend-specific tests in `solvers_interface` (`[presolve]`, `[lp-read]`), so that a backend lacking a feature skips them explicitly, not silently. | - | S |

**Stage B: the `SolverMathOpt` adapter.** The solver names (`MATHOPT_HIGHS`, `MATHOPT_GLOP`, `MATHOPT_XPRESS`) can be
created through `SolverFactory` but stay out of `GetAvailableSolvers` until B6.

| PR | Content | Tests turned on | Size |
| --- | --- | --- | --- |
| B1 | Class skeleton, MPS read and write, LP write (`ModelProtoToLp`, used by `merge_mps`), sizes, names. Other methods throw `NotImplementedFeatureSolverException`. | reading | M |
| B2 | Getters (objective, rhs, ranges, row and column types, bounds), row-type cache, mapping of the `1e20` sentinel to infinity. | reading | M |
| B3 | Modifications: add and delete rows and columns, all `chg_*`. Review point: renaming deletes and re-creates the row, so check that indices stay stable. | modifying | M |
| B4 | Solve, status mapping, primal and dual solutions, parameters (threads, iteration limit, log file through `SolverLogManager`). | solving | M |
| B5 | Basis get, set, read and write, and warm start. | basis | S |
| B6 | `save_prob` and `restore_prob`, exceptions, registration in `GetAvailableSolvers`. The suite passes for the MathOpt backends, except tags `[presolve]` and `[lp-read]`. | all others | S |

**Stage C: opt-in end to end.** No change to the default.

| PR | Content | Size |
| --- | --- | --- |
| C1 | Benders, the outer loop and sensitivity accept `MATHOPT_*` in `SOLVER_NAME`. Parametrise the Benders unit tests (`benders_sequential_test`, `WorkerMasterTest`, `BendersMicroIterationsTest`, `SensitivityStudyTest`, `merge_mps_test`) over solvers. | S |
| C2 | CI job: Benders end-to-end tests (`tests/end_to_end/benders`) and a cucumber subset with MathOpt HiGHS and, on a licensed runner, MathOpt Xpress. Compare on objective and investment within a tolerance. | M |
| C3 | Re-run the A1 benchmark on the integrated code, sequential and MPI, with the `COMPACT` cache. Publish the results in `docs/`. | M, not shipped |
| C4 | Only if C3 asks for it: the master uses `math_opt::IncrementalSolver`, so cuts are added without copying the model. | M |

**Gate G1: team decision.** It now stands in front of the extraction. Proposed criteria, to agree on before A1:

- Every Benders end-to-end study converges with MathOpt HiGHS, and the optimal cost and investments stay within the
  existing relative tolerance.
- Wall-clock time and peak memory stay within agreed bounds of Cbc/Clp, sequential and MPI. The bounds are owned by
  the Xpansion team.
- **MathOpt Xpress matches legacy Xpress** on warm start, duals, speed and licence detection on the RTE HPC images.
  - This is required: once stage E has narrowed the interface, legacy `SolverXpress` no longer fits the Benders code.
  - Fallback, if the team prefers not to block on it: adapt `SolverXpress` to the stage-E interface (E2 cost about
    doubles), and keep the virtual interface (E4).

**Stage D: switch and clean up.**

| PR | Content | Behaviour change | Size |
| --- | --- | --- | --- |
| D0 | Sibling PRs in AntaREST and antares_craft: accept `HiGHS` as a value of Xpansion's `solver` setting (additive). | No | S each |
| D1 | `settings.ini` accepts `HiGHS`. The default and `Cbc`/`Coin` map to MathOpt HiGHS, with a deprecation warning for `Cbc`/`Coin`. End-to-end references are updated in a separate commit. Release note. | **Yes** | S code, large data |
| D2 | `Xpress` maps to MathOpt Xpress. | Yes (same release) | S |
| D3 | Pure move: Clp, Cbc, Xpress, the Xpress-only methods and a frozen copy of `SolverAbstract` and `SolverFactory` go to `legacy_solvers`. `lpnamer`, `presolve` and `exe/presolve` link it. | No | L, move only |
| D4 | Remove the legacy backends and Coin-OR from the Benders solver target. Coin stays in `vcpkg.json` for `legacy_solvers` only. | No | S |

**Stage E: narrow and modernise the Benders solver API, still in the Xpansion repository.** Each PR is
behaviour-neutral, except E5.

| PR | Content |
| --- | --- |
| E1 | Remove from the Benders interface the methods only `legacy_solvers` needs: presolve maps, LP read, `clone`, `add_name`, `set_algorithm`, `set_optimality_gap`. Keep LP write for `merge_mps`. |
| E2 | Vector and span signatures, as in the POC's `LinearSolvers.h`. One consumer family per PR: (a) master and cuts, (b) subproblem workers and basis cache, (c) plugins and row extractor, (d) by-batch and outer loop, (e) merge and merge master, (f) sensitivity. |
| E3 | Error handling: return or throw from `absl::Status` instead of the legacy int status codes (`InvalidStatusException`), and map `TerminationReason` once. |
| E4 | Decide whether to keep the virtual interface as a test seam (`NOOPSolver`, the Xpress fallback) or to make `SolverMathOpt` concrete. Recommendation: keep a narrow interface. Sensitivity and tests use it, and it becomes the public API of the Benders port. |
| E5 | Opt-in features from the POC, in the Benders options file only: separate solvers for master and subproblems, and capability checks when options are read. |
| E6 | Document the Benders solver API as public (header list, stability rules). After phase 3, sensitivity and the remaining Xpansion tooling consume it through the port. |

After E6, [023] phase 1 only packages the code: it moves the files and adds a local vcpkg port, with no solver work
left.

### Alternatives considered

| Alternative | Why not |
| --- | --- |
| Adopt the POC as the Benders repository | Loses the history required by [023], misses features, can't be reviewed, and adds a behaviour change during the extraction. |
| Migrate after phase 3, in the Benders repository | The extracted module and its registry port would carry Coin-OR and the custom Xpress loader, and the new repository's first months would be a solver rewrite. Rejected: the platform needs a clean module before phase 4. |
| Stop after stage D and narrow the interface in the Benders repository | The extraction would move an interface that is about to change. Sensitivity, then consuming the Benders port, would break with every E PR across two repositories. |
| Migrate everything, LPNamer and presolve included | Spends effort on code being retired, and MathOpt has no presolve map. |
| Start stage B on or-tools 9.13-rte1.3 without waiting for the Simulator bump | The POC targets 9.15. Porting it to 9.13 and back doubles the API fixes, so only A1 and A3 start early. Revisit if the Simulator release slips by more than a few weeks. |
| OR-Tools `MPSolver` (linear_solver), which still offers Clp, Cbc and Sirius | Would keep results unchanged, but its basis and modification API is poorer, and OR-Tools is moving its investment to MathOpt. |
| Rename the backend behind `Cbc` without a new name | Hidden behaviour change: users and Web would show "Cbc" while HiGHS runs. |

## Consequences

- Adding a solver becomes configuration (any MathOpt backend), not a new 1,000-line class. HiGHS becomes the
  open-source default.
- [023] phase 1 becomes pure packaging. The Benders module extracted has one solver dependency, or-tools v9.15-rte,
  shared with Simulator, which prepares phase 4.
- **The extraction now waits for the migration.** If the Simulator release on 9.15-rte or gate G1 slips, [023] slips
  with it. The early benchmark (A1) limits the second risk.
- Xpansion keeps a frozen `legacy_solvers` stack for LPNamer and presolve until they are retired. Its end of life
  follows the legacy workflow's support window ([023] open question).
- Default results change once, at D1, in an explicit Xpansion release, before the extraction.
- Resuming a run with a basis written by another backend is not supported. The MathOpt basis format differs from the
  Xpress and Clp formats. Resume must fail with a clear message.

| Risk | Mitigation |
| --- | --- |
| Simulator release on 9.15-rte is late | A1 and A3 don't need it. Revisit the "wait for 9.15" choice if it slips (alternatives table) |
| The gate fails and blocks the extraction | Early benchmark on the POC (A1) before stage B. C4 incremental solver ready as a fix |
| Results change when the default switches (no Clp or Cbc in MathOpt) | Opt-in first (C), tolerance-based end-to-end tests, explicit release (D1), deprecation aliases |
| Slower solves: `math_opt::Solve` copies the model at each solve, and memory grows with the `COMPACT` cache | A1 and C3 benchmarks, C4 |
| MathOpt Xpress below legacy Xpress | Required by G1. Fallback: adapt `SolverXpress` to the stage-E interface |
| Differences between or-tools-rte 9.15 and the official 9.15 used by the POC | A0 and A2 build the MathOpt smoke test on the rte tag |
| Dual and reduced-cost sign conventions differ between MathOpt and the legacy backends | B4 solving tests and the cut tests ported from the POC (`make_cut`) |
| Web and craft reject a new solver value | D0 lands and is released before D1 |
| Stage E touches many files at once | One consumer family per PR (E2 a to f), behaviour-neutral, Benders unit and end-to-end tests as the contract |

## Ecosystem impact

**Primary repo:** antares-xpansion; its result is the Benders module of [023]. **Users:** Xpansion modellers and
analysts (results, `solver` setting), standalone Benders users (options file), HPC operators (Xpress licence, MPI),
Xpansion and Benders developers. **Path:** both (legacy Xpansion workflow and the GEMS investment path through
Benders). **Horizon:** before [023] phase 1.

| Repo | Impact | Change type | Sibling issue |
| --- | --- | --- | --- |
| antares-xpansion | Stages A to E | Feature, behaviour change (D1), refactor | Epic plus one issue per PR above |
| Antares_Simulator | **Upstream prerequisite:** a release built on or-tools v9.15-rte | Pin coordination | Confirm the target version and date with the Simulator team |
| or-tools-rte (fork) | The v9.15-rte release must ship MathOpt with HiGHS and Xpress, and LP and MPS I/O | Build config | To verify with the Simulator team |
| Benders repository (future) | Receives the finished solver layer at phase 3. No solver work there | None | - |
| antares-vcpkg-registry | The Benders port (phase 2) depends on or-tools v9.15-rte: a registry port or the prebuilt archive | Port | To create before phase 2 |
| AntaREST | `solver` enum gets `HiGHS` (D0); the Xpansion view's solver list | Additive | To create |
| antares_craft | `XpansionSolver` gets `HIGHS` (D0) | Additive | To create |
| antares-launcher, GEMS, GemsPy, GEMS-ViewsBuilder | None | - | - |
| antares-doc | `reference/xpansion-settings.md`, `reference/supported-solvers.md`, release-notes feed at D1 | Docs | To create |

**Contracts touched:**

- C10, Xpansion inputs: `solver` gets `HiGHS` (additive). `Cbc` and `Coin` are deprecated and become aliases.
- C6, problem files: unchanged. MPS is still the exchange format between LPNamer and presolve on one side, and Benders
  on the other.
- Benders options (`SOLVER_NAME`, the separate master and subproblem solvers from E5): additive.
- Benders basis files: format changes per backend.
- New: the Benders solver API (E6) becomes a public API of the future Benders port.

**Compatibility:** backward compatible until D1. D1 changes default results and needs an Xpansion minor release with
a migration note. Studies with `solver = Cbc` keep running.

**Sequencing:**

1. Simulator release on or-tools v9.15-rte. A1 and A3 run in parallel.
2. Xpansion A0 and A2.
3. Xpansion B.
4. Xpansion C.
5. Gate G1.
6. AntaREST and craft D0, released.
7. Xpansion D, in a release.
8. Xpansion E.
9. [023] phases 1 to 3.
10. Simulator phase 4 on the same or-tools v9.15-rte.

**Vision check:** this moves Benders toward a solver-agnostic, platform-aligned component and removes about 3,000
lines of backend code before the extraction. Phase 1 becomes packaging, and phase 4 shares one OR-Tools. The cost is
that [023] now depends on the Simulator release on 9.15-rte and on gate G1.

## Open questions

- Which Simulator version ships or-tools v9.15-rte, and when? Do its release archives include MathOpt with HiGHS,
  Xpress and LP I/O? Owner: Simulator team.
- Bounds for gate G1 (time, memory, tolerance) and the benchmark studies. Owner: Xpansion team.
- Is MathOpt Xpress good enough, or does the team accept the `SolverXpress` fallback? Owner: Xpansion team with HPC
  operators.
- Keeping presolve in Xpansion tooling, on `legacy_solvers` (proposed here): to confirm during the [023] inventory
  review.
- How does the Benders vcpkg port get or-tools v9.15-rte? Owner: Xpansion and DevOps, before phase 2.
