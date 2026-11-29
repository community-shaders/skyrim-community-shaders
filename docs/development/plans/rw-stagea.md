# rw-stagea: the read window elimination, Stage A (A2-A4)

Lead `rw-stagea`, branch `rw/stagea` (org_integration f4771deca), worktree `org-port-worktrees/rw-stagea`. /O2 builds (`build/Opt`:
the Dev-Fast preset with `-DSC_DEVFAST_OPTS=OFF -DAFTERMATH=OFF -DTRACY_SUPPORT=OFF`), AE 1.6.1170 unless marked, RTX 5080.
Spec: [read-window-elimination.md](read-window-elimination.md) section 2.3 (A1 was done by rel-windowlease, decision 294).

## A2: the render-safe barrier

`Scheduling::EngineJobs` resolves the serving thread's seven lists at kDataLoaded (the `BSTArray<JobList*>` at AE 0x1431771b8 /
SE 0x142f26648, fatal unless it holds seven) and finds list 4's "Wait For Shadow Culling" entry by its bytes (`mov edx,5; lea
ecx,[rdx-4]; jmp WaitForJobTask`, the jump checked against SE 68167 / AE 69516; a stall-probe thunk is mapped back to the job it
times). Fatal unless it occurs exactly once. In the runtime list it is entry 9: the static table's eight rows before it plus a
marker the list builder adds.

- **Frame rounds** count list 1 ("Main update cells") Begins. Main::Update waits for list 1's end (job event 1) before Main::DrawFrame,
  so on the main thread at the game half the count is the update's round.
- **The barrier** fires once per list 4 round, on the host thread whose `OnEntry` (after the entry ran) counts the last of the
  entries before the wait. List 4 begins only after list 3's jobs are done (the serving thread waits for each list before the next
  Begin), so the barrier means "list 3 done and list 4's pre-shadow entries done".
- A list 4 round that closes without its barrier is fatal (the round check), and so is a frame-job update whose list 1 round had no
  barrier by the frame-job wait (`CheckBarriers`, a MainTick callback).
- The stall probe logs a `barrier` hop (and, for A3/A4, `group_in` and `group_out`).

Runs (`native-vulkan+sched-census+sched-invariant`, uncapped, pose watch and `dclf.stats`; stage `rw-stagea`, A2 build, which
changes no behaviour):

| | 4 CPUs (`rwa-a2-u4`, 7,365 updates with hops) | 16 CPUs (`rwa-a2-u16`, 7,368) |
|---|---|---|
| list 3 or pre-shadow list 4 job ends after the barrier | 0 | 0 |
| ... after today's sampling start | 1,180 (16.0%) | 3 (0.04%) |
| capture to barrier, p50 / p90 / p99 | 1.08 / 2.05 / 3.83 ms | 0.58 / 0.74 / 1.04 ms |
| capture to sampling start | 1.49 / 2.12 / 3.33 ms | 1.25 / 1.64 / 2.17 ms |
| barrier to sampling start | 0.33 / 0.79 / 1.42 ms | 0.66 / 0.99 / 1.44 ms |
| barriers / frame rounds | 16,884 / 16,884 | 21,044 / 21,044 |
| job counting (phase 3) | every round matched, 16,939 frame-job checks | every round matched, 21,104 |
| updates/s still / turn / walk | 170 / 122 / 221 (other processes up to 10.9 CPUs) | 253 / 236 / 310 |

So at 4 CPUs today's sampling starts beside the engine's list 3 or 4 writers in 16% of updates (more than the 2-14% the RE lead
measured per job), and the barrier would rarely hold it back: it fires a median 0.33 ms before the sampling would start.
