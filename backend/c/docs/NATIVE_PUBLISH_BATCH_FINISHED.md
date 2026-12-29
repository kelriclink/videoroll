# Native publish batch-finished notifications

`publish-batch-finished-worker` runs immediately and on a five-second schedule;
`publish-batch-finished-tick` processes one page. Both require the existing
`VIDEOROLL_V2_NATIVE_OUTBOX_ONLY=true` before connecting, and neither is started
by API or deployment scripts. Use only after the Rust publish-event consumer
and applicable manual tick commands are stopped and drained.

The selector reads only due `native_pending` `rust.publish.batch_finished`
events with an exact existing batch and task. It shares the 32-row keyset
reader with `publish-cleanup-*`, but each command keeps its own cursor and
does not invoke the other handler. A scan or transaction failure does not
mint a new event; subsequent sweeps read the original ledger. Shutdown stops
between transactions.

The handler locks task → batch → event → inbox and rechecks the operation
key, payload, owner and prior evidence. Ambiguous historical operations are
deferred; already-completed native receipts acknowledge without re-emitting
the workflow notification. A new receipt, optional `publish.batch.finished`
notification, and outbox ACK commit together. A superseded event has no
workflow side effects. Neither command settles task/job/workflow state,
uploads media, or adopts legacy events.

Offline verification uses the native unit test and the transaction fixture
`tests/outbox_batch_finished_isolated.py`. Run the real worker in a private
network namespace with fresh PostgreSQL and synthetic rows:

```sh
parent=$(readlink /proc/self/ns/net)
unshare -mn --propagation private python3 -B backend/c/tests/outbox_batch_finished_resident.py \
  --parent-netns "$parent" --c /path/to/videoroll-c
```
