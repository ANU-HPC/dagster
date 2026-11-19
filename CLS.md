# Running Dagster with CLS helpers

With `--helper_backend cls`, Dagster's helper ranks run a continuous local search (CLS) solver instead of gNovelty+. Each helper rank launches a Python worker process and passes it the CDCL worker's DAG node, the job's incoming message and the CDCL's current assignments. The worker's advice goes back to the CDCL through an MPI window, as decision literals or as saved phases (`--advice_mode`).

The CLS used is AFSAT ([accelerated-fourier-sat](https://github.com/cjchristopher/accelerated-fourier-sat)), a GPU solver whose `afsat_worker.py` speaks the bridge's line protocol and runs batches of descents on the GPU. This guide uses AFSAT throughout. Another CLS can be used by writing a worker that speaks the same protocol; `dagster/gnovelty/afsat_main.cc` defines it.

## Modes that run helpers

Helpers run only in **mode 1** (`-m 1`: a TiniSAT worker and `-k` helpers per solving unit) and **mode 2** (`-m 2`: as mode 1, plus a strengthener). Modes 0, 3 and 4 have no helper ranks, so `--helper_backend cls` has no effect there and nothing runs on the GPU. In particular, mode 4 (MiniSat workers) cannot run with helpers.

## 1. Install AFSAT

AFSAT needs Python 3.10 or later, and JAX with CUDA for an NVIDIA GPU.

```bash
git clone https://github.com/cjchristopher/accelerated-fourier-sat.git
cd accelerated-fourier-sat
python3 -m venv venv
source venv/bin/activate
pip install "jax[cuda12]" jaxopt jsonargparse tqdm sparklines
```

Use `main` at or after commit `09f2044`. Earlier versions do not have the live worker that the bridge in this branch expects. If your GPU or driver needs a different CUDA version, see the [JAX installation guide](https://docs.jax.dev/en/latest/installation.html).

Check the installation from the repository folder:

```bash
python -c "import jax; print(jax.devices())"   # should list CudaDevice entries, not only CpuDevice
python -c "import afsat_worker; print('ok')"
```

## 2. Build Dagster

Build the `AFSAT-Integration` branch as in the [README](README.md#build), with glog, CUDD and MPI. The bridge is compiled into `dagster` itself, with no extra dependency.

## 3. Run

The number of MPI ranks for `G` solving units with `k` helpers each is `1 + G(1 + k)` in mode 1, and `1 + G(2 + k)` in mode 2.

Here is an example with two solving units and one AFSAT helper each (5 ranks):

```bash
AFSAT=/path/to/accelerated-fourier-sat

export XLA_PYTHON_CLIENT_PREALLOCATE=false     # needed when helpers share a GPU
export AFSAT_WORKER_MODE=stream AFSAT_ADVICE_CONDITION=message AFSAT_ADVICE_MIN_AGREE=0.8
export AFSAT_WORKER_BATCH=32
export GLOG_logtostderr=1 GLOG_v=1             # v=1 adds the CDCL's ADVICE_STATS lines

mpirun -np 5 ./dagster -m 1 -k 1 -e 0 -i 1 -d 30 -s 100 \
    --advice_mode phase_force \
    --helper_backend cls \
    --cls_python_activate "$AFSAT/venv/bin/activate" \
    --cls_python_script "$AFSAT/afsat_worker.py" \
    -h /tmp/dagster_run \
    problem.dag problem.cnf
```

**Helper options:**
- `--cls_python_script` (required): path to `afsat_worker.py`. Use an absolute path.
- `--cls_python_activate`: the environment's `activate` script. The bridge launches Python through `bash -lc`, after this activation. Without it, the bridge runs `python3` (or `--cls_python_executable`) from the rank's `PATH`, and that interpreter must have JAX and AFSAT's dependencies.
- `--cls_visible_gpus`: the GPUs the helpers may use, as a comma-separated list. The default, `all`, uses `CUDA_VISIBLE_DEVICES` if it is set, and otherwise every GPU `nvidia-smi` lists.
  - The helpers on each host are dealt over those GPUs in turn.
  - With more helpers than GPUs, helpers share a GPU and Dagster logs a warning.
  - Dagster stops if it finds no GPU.
- `--cls_gpus_per_helper`: GPUs per helper. The default, `0`, gives each helper (GPUs ÷ helpers on the host), and at least one.
- `--advice_mode`: how the CDCL uses the advice.
  - `decision` (default): the suggested literals become decisions.
  - `phase`: they become saved phases.
  - `phase_force`: they become saved phases that also override the activity-based polarity.
- `-s`: the number of literals per suggestion (decision mode), or of phases written per refresh (phase modes).
- `-d`: the CDCL sends its current assignments to a helper each time its decision depth reaches a multiple of `-d`, to its helpers in turn.
- `-h`: with `--helper_backend cls`, Dagster writes each DAG node's CNF to files. If `-h` is not given it uses `/tmp/dagster`. On a run over several hosts, point `-h` at storage every host can read.

**Worker settings** are environment variables, because the bridge passes no AFSAT flags. They are listed under "Dagster helper" in AFSAT's README. The example uses the settings of our SHA-1 runs:
- `stream`: continuous descents, pooled across batches;
- `message`: descents conditioned on the job's incoming message rather than on the CDCL's current assignments;
- `AFSAT_ADVICE_MIN_AGREE=0.8`: no advice for a variable unless at least 80 % of the best descents agree on its value;
- batch 32 per GPU.

## 4. Checking that the CLS helpers are running

- **`nvidia-smi`:** shows one `python` process per helper on its GPU, once the helpers have started.
- **Dagster's log:**
  - at `GLOG_v=2`, each worker's messages appear as `AFSAT helper: ...`;
  - at `GLOG_v=4`, the bridge also logs each launch, the GPUs it bound (`selected CUDA_VISIBLE_DEVICES=...`) and every message it passes on.
- **The CDCL's advice counters** (`GLOG_v=1`): `ADVICE_STATS` lines, logged every 2^16 decisions and at the end of every job (`job_end`).
  - In decision mode, `from_suggestion` and `suggestion_share` give the decisions taken from helper advice.
  - In the phase modes, `phase_refreshes` and `phase_hints` give how often phases were written, and how many.
  - `helpers=0` means that job had no helper.
- **Bridge traces:** each worker writes every line it sends to `afsat_bridge_w<rank>_h<helper>_p<phase>_<pid>.log`, in `$AFSAT_BRIDGE_LOG_DIR` (default `/tmp`). This file is empty or missing if the worker failed to start.
- **Worker failures:**
  - At `GLOG_v=5`, any other output from the worker, Python errors included, appears as `python output: ...`.
  - If a worker dies, the bridge relaunches it a few times and then leaves that CDCL without advice, logging `relaunch budget exhausted`.

**Start-up:** a helper compiles its node's problem with JAX before it gives any advice. That takes several seconds, and tens of seconds for large problems. AFSAT caches the compiled programs in `/tmp/jax-cache`, so later runs on the same host start faster. A run that ends within the first seconds may finish before any advice arrives.

## 5. What to expect

The CLS helper is experimental. With AFSAT, on SHA-1 preimage instances (21–23 rounds, decomposed through a 16-round relaxation) no setting has yet made Dagster reliably faster. In a paired test where each run had to extend the correct relaxation trace at 21 rounds:
- phase advice was closest to neutral (1.14× the no-helper time, not significant);
- advice as decisions was significantly slower (1.58×).

Giving the helpers' cores to extra CDCL workers instead (mode 0) did about as well as the best helper setting. When evaluating the helper on a new problem, compare it against mode 0 with the same number of ranks.

**Choosing `-e`:** to find one solution, use `-e 0`. With `-e 3`, each worker takes only the first solution of each message it is given. On a DAG whose first node has many solutions, such as a SHA-1 relaxation, the workers can all take the same first solution, find that the next node refutes it, and end without a solution. In one test on a 21-round SHA-1 instance, eight workers with `-e 3` ended this way within two seconds.

## Known issues

### One-sided windows on Open MPI 2.0 to 4.1.x

- **The problem:** on these versions, the default window component (`osc/rdma`) gives every CDCL–helper group on a host the same shared-memory file. The resulting errors are:
  - `MPI_Win_allocate` failing at start-up, after "A system call failed during shared memory initialization";
  - or, without any error, groups sharing one window and mixing their advice.

  This affects AFSAT and gNovelty+ helpers alike. It becomes more likely with more groups per host: on one laptop it aborted 8 of 8 runs with eight AFSAT groups, and 2 of 14 with four gNovelty+ groups.
- **The fix:** when Dagster runs with one of these versions, it now selects `osc/sm` itself, with `pt2pt` for groups that span hosts. No flag is needed. It checks the version of the library the run loads, so a build against 4.x run with 5.x is left alone. An `--mca osc` setting given to `mpirun` is kept.
- **Older builds:** with a build from before this change, pass `--mca osc sm,pt2pt` to `mpirun`.
  - `--mca osc pt2pt` also works, but every advice read then goes through the helper's MPI progress.
  - Open MPI 5 does not have the problem, and has no `pt2pt` component, so drop the flag there.

### Runs that solved but never wrote a solution (fixed)

Older builds could find the solution and then hang without writing it, until the job's time limit.
- **The cause, a CDCL–helper deadlock:** after taking a helper's solution, the CDCL stopped receiving solutions from its helpers. A helper that found another one blocked in its send. At the end of the job the CDCL waited for that helper in `MPI_Win_free`, and both stayed blocked. That worker never reported to the master again.
- **Why the solution was lost:** at the first solution of the DAG, the master waits until every worker has reported back before it writes the solution and stops them. The stuck worker never did. This affects gNovelty+ and CLS helpers alike, most often on nodes where the helper finds solutions easily.
- **The fix:** the CDCL now always keeps a receive posted for its helpers' solutions. At the end of each job it receives until every helper has sent an end-of-job marker. Busy workers then report within `-j` decisions of the first solution.
- **An earlier workaround removed:** an extra `break` in the master stopped it at once instead. That could leave a worker blocked sending its last report, so it has been removed.
