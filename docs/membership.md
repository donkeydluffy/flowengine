# Dynamic membership

Devices and channels join and leave a running graph (FR-GRAPH-009) through the device
templates of [subgraph instances](../README.md) and a whole-instance
[revision cutover](cutover.md): the item list is edited, the graph is expanded again, and the
deployment switches to the result at a checkpoint barrier with the next Membership Epoch.
Graph-segment switching is not in milestone C; the whole instance pauses for the switch.

## The operation

`ControlPlane::change_membership()` (Control API `deployments.membership`,
[control-api.md](control-api.md#membership-changes)):

| Step | What happens | On failure |
|---|---|---|
| Claim | the deployment is held like a cutover (no other cutover, membership change or debug session) | refused, nothing changed |
| Edit | the revision the deployment runs, which must be its graph's current revision, gets the items added (at the end of `items`, with their `params`) and removed (by key) | refused (`NotFound`, `AlreadyExists`, `InvalidArgument`), nothing changed |
| Expand | the edited document is loaded as `documents.publish` would (its subgraphs are the ones the revision inlines); the flat node IDs of the removed items (old expansion) and the added items (new expansion) form the `MembershipChange` | refused with the loader's error (a graph output or edge naming a removed item, a bad parameter), nothing changed |
| Cutover | the profile's `resourceBudget` is checked again ([cutover.md](cutover.md#resource-budget)); `Engine::cutover()` with `instance.membership_change` and Membership Epoch = the old instance's + 1, the deployment's profile, run config and inputs ([cutover.md](cutover.md)) | a profile over its budget is refused with `409 FailedPrecondition`; otherwise the old run continues (Warm) or was restarted (stop/start); nothing is published |
| Publish | the edited document becomes the graph's next revision (published by the caller) and its current one, unless another revision was made current during the change; the deployment runs it | see below |

Nothing is published before the cutover succeeded, so a refused or failed change leaves no
revision behind. If publishing then fails (the repository directory cannot be written), the
deployment keeps the new instance, the call fails naming the reason, and the deployment's
`graphRevision` is 0 until it is cut over to a published revision; a membership change
refuses it meanwhile.

A revision published (or rolled back to) while the change runs stays current: the change's
revision is published after it but not made current, the deployment runs it, the audit detail
says so, and the next membership change of the deployment is refused until it is cut over to
the current revision.

The graph's draft is not touched, and a draft put before the change cannot undo it:
`documents.publish` refuses it with `409 FailedPrecondition` (it predates the change's
revision). Get the current revision, apply the draft's edits to it, put the result and
publish that. Other deployments of the same graph keep the revision they run; the next
membership change of one of them is refused until it runs the current revision.

## Compatibility

A Warm cutover needs every node of the old revision in the new one, and every stateful node
of the new one in the checkpoint (`restore_issues()`, shared by `check_cutover()` and
`InstanceOptions::restore_from`). Leaving and joining items break exactly that, so a
`MembershipChange` exempts the nodes it names, and only them:

- `left`: nodes of the checkpoint that the new revision no longer has. Their state records and
  buffered Input Group packets are not restored (reported as `compatibility.dropped`); the
  records stay in the state store with the checkpoint.
- `joined`: nodes of the new revision that the checkpoint does not have. They initialize as a
  fresh instance would (`InitializeStateContext::restoring()` is false; stateful ones are
  reported as `compatibility.fresh`); sources start at their beginning.

A node listed as left that is still in the new revision or not in the checkpoint, or listed as
joined that is not in the new revision or is in the checkpoint, is an issue: the lists must
match the change. Every other node follows the normal rules (the items that stay carry their
state; Input Group IDs persist), so a membership change combined with any other incompatible
edit is refused unless `allowStopStart` downgrades it, as for any cutover. A deployment profile
or run config naming a node of a leaving item fails the new instance (`NotFound`): the old run
continues.

## Membership Epoch

The new instance's Membership Epoch is the old one's + 1 (`Engine::cutover()` picks it when
`instance.membership_epoch` is 0 and the change is not empty; a given epoch must be higher;
`InstanceOptions::restore_from` with a change does the same from the checkpoint's epoch). Every
packet the new instance's nodes create, and every packet entering through a graph input, carries
it; the checkpoint, FreezePoints and recordings record it.

Packets keep the epoch they were created in. Packets buffered in Input Groups at the barrier
are restored with the old epoch (a checkpoint written before Membership Epochs has none, and
its packets take the new instance's, as before). What happens to them depends on the group's
`EpochRule`:

- `SameConfigAndMembershipEpoch`: they only match packets of the old epoch. Partners that
  arrive after the switch carry the new epoch and never join them; the old ones are resolved
  by the group's missing policy (timeout, `DropIncomplete`, ...) or end with the run. A bundle
  therefore never mixes devices of two memberships.
- `SameConfigEpoch` (the default) and `Ignore`: the Membership Epoch is not compared, and
  restored packets match new ones as before the change.

## Events, audit and recordings

- The engine's `Cutover` event of a membership change names the epochs and the node counts:
  `...; Membership Epoch 1 -> 2 (3 nodes joined, 0 left)`.
- `deployments.membership` needs `publish` and is audited as `Publish` (target `deployment
  <id>`; the detail names the template, the added and removed keys, the epochs and the
  cutover summary), whether it succeeds or not.
- A recording that observes the deployment holds a Membership record for each instance
  (both epochs), the packets of both, and the `Cutover` timeline entry
  ([recording-format.md](recording-format.md)).

## Prepare-supplied device lists

A Run Plan's Main phase can take its device list from the Run's Prepare phase (FR-PREP-005)
instead of the graph document: `PhaseOptions::device_template` (`"options": {"deviceTemplate":
"cams"}` in a Run Plan document) names a device template of Main's graph, and the devices
Prepare lists with `PhaseContext::add_device(key, params)` replace that template's items for
the Run. The published graph and plan do not change; every Run expands its own list.

| Case | Main runs |
|---|---|
| Prepare committed one or more devices | the graph with the template's items replaced by the devices, in order (`{"key": <device>, "params": <its params>}`) |
| Prepare listed no device, was skipped, or the plan has no Prepare | the graph as published (the document's items) |
| Main names no `device_template` | the graph as published; the devices are an inventory only, as before |

What Prepare can supply is only the list: an item key (letters, digits, `_`, `-`, no `__`) and
values of the subgraph parameters the template declares. Nothing else of the document is
touched, so Prepare cannot add nodes, node types, edges or other executable content. The edited
document is loaded as `documents.publish` would, during Prepare's commit check (before
anything of Prepare is committed), so a bad key, a device listed twice, an undeclared or
mistyped parameter, or an edge or graph output naming an item the list leaves out fails the
Prepare attempt: it is rolled back (artifacts dropped, rollback actions run) and the Run ends
`PrepareFailed` with `Prepare commit check: phase Main is not deployable: Prepare device list
for device template '<id>': <error>`. In the error, `$.instances[i].items[n]` is the n-th device
of the list. Retries of Main reuse the expansion.

The plan is checked when it is built: `device_template` is for Main only, Main's graph must
have that template (a graph loaded from a document), and the plan needs a
`DeviceTemplateExpander` (`text::load_run_plan()` sets `text::device_template_expander()`; a
`RunPlanBuilder` user sets it). Without `FE_WITH_TEXT` no graph has a device template, so no
plan can name one.

Main's instance is a fresh one: its Membership Epoch is 1, as for every phase instance. The
`PhaseEntered` record of Main lists the expanded graph's revision and `devices <id> (<n> from
Prepare)` among its inputs. Deployment and run config entries of the Run Request are checked
against the published graphs when the Run starts, and apply to the nodes the expanded graph
has: a node of a device that only Prepare lists cannot be configured by node ID (set it
through the device's params), and an entry for a document item the list leaves out does not
apply. Debug breakpoints are checked against the published graphs in the same way. A recording
that observes the Run describes the expanded graph (its own process-local revision) as it does
any graph it taps.

## Not in this release

- Runtime join/leave detected by the engine itself (device discovery): a membership change is
  requested through the Control API or `Engine::cutover()`.
- Graph-segment switching: the whole instance drains and pauses for the switch.
