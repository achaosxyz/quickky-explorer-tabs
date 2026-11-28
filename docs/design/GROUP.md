# Group

## Status

`GroupModel` implements ordered tab identity, selection, removal, and reordering
without Win32 side effects. `WorkspaceController` composes it with the hook
client for experimental real-window admission and visibility switching.
See the [overall design](PROJECT_DESIGN.md).

## Responsibility

The native backend retains a main frame and admits eligible source frames only
after validating every folder against the optional test root. It snapshots the
active source GUID/PIDL, acknowledges native destination creation, and removes
only that same source GUID after destination selection restoration and source
selection revalidation. Destination restoration performs bounded initial-folder
readiness polls before the controller's final GUID/PIDL confirmation; a loading folder
is not an immediate transfer failure. A single pending native transfer retains
source/destination attachment identities, the source and created GUIDs, original
folder/selection, destination-add input generation and restore progress. An
acknowledged restore or pre-removal readiness poll resumes on a later pass
without another add. That includes input during validation: it cannot quarantine
a source by itself. After add, the next pass uses fresh public folder coverage
rather than the snapshot from before creation. Pending roots retain their leases
while public folder coverage is incomplete; no further mutation is allowed until
both scopes are confirmed. An eight-second budget begins after add is acknowledged
and is not renewed by readiness replies. Expiry releases the pending slot without
closing either side or retrying the add. Proven out-of-scope paths,
identity/lease loss or genuine changed state still abort rather than discarding
the source. A write-ahead mutation barrier spans native add and final removal;
recovery cannot lose an uncertain add merely because its entry changed. The
barrier clears only on confirmed removal, or an explicit stop/new enablement.
Entries cancel leases immediately on release, but in-flight exchanges
retain shared client ownership. Every returning callout rechecks the same pending
transfer and both original entry identities before continuing, publishing
completion or revealing a destination. Unconfirmed mutation or final source-state
failure quarantines without deleting/retrying. Remaining source tabs are handled
on later reconciliations. Each pass reports confirmed native-transfer progress
as a scheduling hint so the application can queue the next pass without waiting
for its one-second recovery timer. A known pending transfer also schedules a pass
after 100 ms without claiming successful migration. The completion hint resets
before every pass and on stop; it does not relax validation, authorize another
mutation, or infer rollback. An unacknowledged mutation or settled validation
failure blocks that source identity until disable/re-enable; automatic retries must
not duplicate tabs. Disable/exit removes integration without splitting native
tabs back into windows.

Own workspace collection policy. On Windows 10, own Quickky tab identity,
ordering, selection, and placement; on Windows 11, select the main native frame
and coordinate native-drop transfer without duplicating native tab state or
promising intact browsing history or all view state.

## Contract

- The Windows 10 model represents managed Explorer folder windows. Windows 11
  native tabs remain owned by Explorer and are not mirrored as custom tab labels.
- On Windows 11, select a surviving eligible main frame and merge subsequent
  eligible source frames through verified native transfers. Reconcile uncertain
  outcomes instead of repeating a transfer or closing a source blindly.
- After every confirmed native transfer, request reveal through the destination's
  bound hook client with the created GUID. Normal, maximized and minimized main
  frames all request foreground activation and file-view keyboard focus; only
  minimized frames are restored. Source removal carries the bound destination
  process identity so its Explorer process can delegate foreground permission
  before its last window closes; the controller's background thread cannot grant
  source-side authority after the fact. Ordinary reconciliation, unsupported candidates
  and failed/uncertain transfers never activate it. A failed reveal must not change
  confirmed progress or retry the consumed source tab.
- Scope grouping to the current user session and active virtual desktop.
- Admit a window only after the integration confirms safe attachment.
- After batch admission, retain a visible managed foreground window as active;
  candidate handle ordering must not hide the user's current foreground root.
- Duplicate admission is idempotent and does not change selection. A conflicting
  lifetime for the same handle must be removed before admitting its replacement.
- Removing the active tab selects its right neighbor, or its left neighbor when
  no right neighbor exists. Removing the last tab clears the active selection.
- Reordering preserves tab IDs and active selection; invalid requests do nothing.
- The `+` command targets the active tab's current folder and uses normal capture
  for the newly opened Explorer window; labels are not a navigation backend.
- Queue New input with its source-thread PIDL snapshot; later navigation must not
  change the destination. Clone bounded validated PIDL bytes without Shell COM
  inside the synchronous IPC receiver, then resolve names/launch after return.
- The candidate presentation strategy shows the active Explorer window and hides
  inactive members, without reparenting them into a foreign-process container.
- Tab switching must preserve usable focus and common window placement. Taskbar,
  Alt+Tab, minimize/maximize, snapping, and modal dialogs require explicit tests.
- Closing a tab closes only its associated folder window. There is no close-all
  action; application exit restores members and never terminates Explorer.
- Recovery and explicit detach restore windows instead of applying close actions.
  The integration retains the state needed to undo all Quickky mutations.

## Boundary

`WorkspaceController` composes the existing pure group and capture models with
the scoped hook client. It owns admission, shared placement, selection, close,
and click-time folder launch. Original HWNDs are never reparented. A hidden
managed window remains managed until destruction or identity change; new visible
candidates obey the optional explicit test-root boundary. At most 32 windows
are admitted by the current bounded bridge; additional windows stay ordinary
Explorer windows. Failed attachment
does not hide anything. A failed presentation stops the scoped workspace and
cancels its attachment leases instead of leaving a partially hidden group.
Release cancels the kernel lease before requesting detach. If the target cannot
acknowledge, controller membership is retired and restoration is delegated to the
already-signaled target watchdog; it is not reported as confirmed restoration.
This terminal handoff differs from a retryable pure-model restore transaction.

Each custom attachment remembers only acknowledged publication state. Compare
tab IDs, bounded labels, and selection before Configure; compare desired visibility
and placement before Present, also correcting externally changed visibility.
Hidden members need no placement update until shown. A new attachment has no
publication state, and Stop discards it. Health and folder checks are not skipped.
Folder enumeration is shared within each read-only validation phase. Initial
batches never authorize Commit or native mutation: those boundaries require
fresh checks after Prepare or immediately before transfer.
Automation may pump messages, so the batch is also bound to pre-call attachment
identities. Reconciliation skips attachments absent from that identity snapshot,
missing from the folder results, or replaced with another generation. It does
not confuse missing coverage with a covered empty/invalid result. A deferred
removal rechecks the nominated identity before releasing a current entry; normal
later reconciliation supplies fresh coverage. This is not a general nested
Refresh/input-dispatch architecture: the application still queues input until
synchronous work unwinds.

No session persistence, tab drag-out, multi-group mode, or path-based state
reconstruction is included in the scaffold. Do not turn window grouping into a
general-purpose application container. Presentation belongs to [Chrome](CHROME.md).

## Acceptance evidence

`core.model` validates ordering/selection and capture coordination without Win32
side effects. Scoped Windows 10 build 19045 checks cover capture, selection,
current-folder opening, tab close, maximize/minimize/restore, tray disable/re-enable,
normal exit, and controller-loss restoration. Scoped Windows 11 checks cover
native merge into a maximized destination, multi-tab sources, current-folder
`+`/Ctrl+T, and preserving merged tabs on exit; the matched profile and limitations
are recorded in [Explorer](EXPLORER.md). Focus, modal dialogs, snapping, and other
release gates still need independent evidence.
