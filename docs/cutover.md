# Revision cutover and Domain updates

A running graph changes topology through a new Graph Revision and a cutover (FR-GRAPH-013);
an execution domain changes its workers and CPU placement on the Warm config path
(FR-CPU-007, PRD §23.3). Both are in `fe_core` (`include/flowengine/engine.h`,
`src/cutover.cpp`); the Control API exposes them as `deployments.cutover` and `domains.update`
([control-api.md](control-api.md#revision-cutover)).

## Warm cutover

`Engine::cutover(from, to, options)` switches the active FiniteBatch or ContinuousStream run of
graph instance `from` to revision `to` of the same graph, as a whole instance (graph-segment
switching is not in milestone C):

| Step | What happens | On failure |
|---|---|---|
| `Check` | the request, the old run's state, `check_cutover()` | nothing changed |
| `Checkpoint` | the old run drains at a checkpoint barrier: each source inserts the barrier after its last activation and is not activated again; once the barrier reached every sink, the run pauses (no dispatch) and the checkpoint is written | the old run resumes (`ResumeOld`) |
| `Instantiate` | `to` is instantiated with `restore_from` = the checkpoint (Configure..Warmup run while the old instance waits) | the old run resumes |
| `Start` | the new run starts and is waited for until `Running` | the new instance is destroyed, the old run resumes |
| `StopOld` | the old run stops (`Immediate`: what it still holds is in the checkpoint) | reported in the step; the new run keeps going |

Everything before the barrier is processed by the old instance and everything after it by the
new one: sources resume from their checkpointed positions, nodes get their state records
(migrated to the new state schema version), Input Group buffers are refilled and the Config
Epoch and runtime configuration continue. Outputs therefore neither repeat nor go missing as
far as the sources can reposition (`SourceRecovery::Offset` / `FrameRange`; a
`NotRecoverable` source continues from wherever its device is) and the nodes'
`RecoveryCapability` allows. Graph inputs are repositioned by the engine: the packets of
`CutoverOptions::run.inputs` that the old run's graph inputs emitted before the barrier are
skipped (counted in `CutoverReport::skipped_inputs`), so the old run's inputs can be passed
again (after several cutovers, pass what the previous ones did not skip). A node that forms an
output from data it buffered before the barrier (an Input Group timeout firing) between the barrier's completion
and the pause may deliver it twice; the pause is applied when the barrier completes, so the
window is the completion itself.

While the cutover holds the old run, its `pause`, `resume`, `drain`, new runs and config
transactions (Warm and Hot: they would not reach the checkpoint) are refused with
`FailedPrecondition`; a `stop` is honoured: requested before the new run took over, it fails
the cutover (the new instance is destroyed, the old run ends as asked). A stop/start cutover
holds the old instance the same way until its run stopped. A
cutover is refused when the old run is paused (resume it first), stopping, held by a Warm
update or another cutover, or a debug session is open on the instance (close it first: its
breakpoints would hold the barrier).

### Compatibility and the stop/start downgrade

`check_cutover(from, to)` applies the rules of `InstanceOptions::restore_from` before anything
happens, on the flat node IDs of the expanded graphs (`<instance>__<node>` for subgraph
nodes):

- the same graph name;
- every node of `from` in `to`, with the same type and Input Groups of the same IDs (a
  checkpoint holds every node, stateless ones included, so removing a node or changing its
  type is incompatible);
- every stateful node of `to` in `from`;
- a `StateMigrator` chain from each node's state schema version in `from` to its version in
  `to`.

The report lists the issues and the stateful nodes `carried` and `migrated`. An incompatible
cutover is refused with `FailedPrecondition` naming the issues, unless
`CutoverOptions::allow_stop_start` is set: then it is explicitly downgraded (`mode`
`StopStart`, a Warn `Cutover` event): `to` is instantiated fresh, the old run stops with
`CutoverOptions::stop_old` (Graceful within 5 s by default), the new run starts. State is not
carried over and sources start over. If the new run then fails to start, the old instance
starts again with `CutoverOptions::run` (`RestartOld`).

### Gap and report

`CutoverReport` lists the steps that ran with their status and times, the compatibility
report, the checkpoint, the new instance's Membership Epoch, `old_halted_ns` (the barrier's
completion; for stop/start the old run's end), `new_running_ns` and `gap_ns` (their
difference: the time no instance dispatched), and `old_last_output_ns`, which with the new
run's `RunProgress::first_output_ns` gives the output gap. The engine publishes a `Cutover`
event with the outcome (Info) or the failure (Warn). The report's and the event's revisions
are the graphs' `GraphRevision::revision()` numbers unless `CutoverOptions::from_revision` /
`to_revision` name others (the Control API passes its repository revisions; a `to_revision`
of 0, not numbered yet, reads "a new revision" in the event).

### Membership changes

`CutoverOptions::instance.membership_epoch` = 0 keeps the old instance's Membership Epoch (the
checkpoint's). A membership change (FR-GRAPH-009) is a cutover to a revision whose device
template gained or lost items: `CutoverOptions::instance.membership_change` names the nodes of
those items, which the compatibility rules above then exempt (the leaving items' nodes are
dropped, the joining items' nodes start fresh), and the new instance gets the next Membership
Epoch. See [membership.md](membership.md); the Control API's `deployments.membership` edits the
item list, re-expands the graph and cuts over.

### Resource budget

A cutover (and so a membership change) checks the deployment's profile `resourceBudget`
(D12) again against the engine's plugin hosts and the profile's remote peers, as
`deployments.create` does, since both may have changed since the deployment was created. A
profile that exceeds its budget, or leaves a budgeted request unbounded, is refused with
`409 FailedPrecondition` (`budget.resource-exceeded` / `budget.resource-unbounded`, see
[control-api.md](control-api.md)) before any peer is connected or the deployment is touched:
the old instance keeps running.

### Debug sessions, shadow runs, recordings

- A debug session on the old instance refuses the cutover (Control API: `debug.open` is
  refused while a deployment is being cut over).
- A shadow run attached to the old instance through the C++ API stays attached to it: end it
  before destroying the old instance. The Control API ends a deployment's shadow run with the
  cutover and keeps its last report with `endReason`.
- A recording taps graph instances when they are created: one that observes the old instance
  observes the new one too (through the Control API, which taps every new instance while it
  records), holding both instances' Graph and Membership records, their packets, and the
  `Cutover` timeline entry ([recording-format.md](recording-format.md) 1.4).

## Domain updates

`Engine::update_domain(options, timeout_ns)` changes execution domain `options.name`'s worker
count, `max_inflight_per_node`, placement, CPU selector, failure policy and QoS:

1. validate (`validate_execution_domain()`; the domain exists; `low_latency` unchanged) and
   plan the placement: under `CpuFailurePolicy::Fail` a placement the platform or machine
   cannot honour fails here with nothing changed;
2. hold every graph instance with nodes on the domain as a Warm config transaction does
   (drain, then pause; new runs wait), within `timeout_ns`;
3. stop the domain's workers (each finishes its activation; queued ones stay queued) and start
   the new ones, which bind and report their Effective CPU Set; if a Restrict binding fails
   under `Fail`, the previous placement is restored and the call fails;
4. recompute the concurrency slots of the nodes on the domain and resume the runs as they were.

`DomainUpdateReport` holds the domain's metrics before and after (Requested, Resolved and
Effective CPU Sets in `cpu`), the instances held and how long. A `DomainUpdated` event names
the change. The `default` domain cannot be Restricted (it runs graph inputs, outputs and
unplaced nodes). Moving a node to another domain changes the graph: publish a revision and cut
over to it. macOS and iOS cannot bind threads, so Restrict fails (`Unimplemented`) or degrades
per the policy, and the Effective CPU Set stays empty there.

Thread Service threads of the domain's nodes (`LifecycleContext::start_thread()`) are not
restarted: the engine cannot restart node code, so they keep the placement they started with
and report `NodeThreadMetrics::predates_update`. A placement restored after a failed update
also counts as an update. Threads started afterwards apply the domain's current placement.

## Limitations

- Whole-instance cutover only: the whole graph drains and pauses for the switch; the gap grows
  with the time to drain in-flight data, instantiate and warm up the new revision.
- Removing a node, even a stateless one, cannot be done warm (the checkpoint names it);
  downgrade to stop/start or keep the node. A membership change is the exception: the nodes
  of the items that left are named in `membership_change.left`.
- A cutover and a Domain update must not be called from a node, output or progress callback.
- Windows/Linux/Android Effective CPU Set changes are exercised by the tests on those platforms
  only.
