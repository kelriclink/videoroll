# Task queue ordinary padded i64 query parity

Source-first: Rust `subtitle_queue_v1::{QueueQuery,task_limit,queue_get}`
deserializes Query limit Option<i64> using serde_urlencoded Rust decimal
parsing, then defaults None or zero to 200 and clamps other values to
1..2000. A positive/negative i64 in decimal with leading zeroes remains
valid even if the spelling is longer than 63 bytes. An earlier C
`subtitle_broker_handler` special case used a 64-byte auxiliary buffer,
so a valid padded ordinary limit could incorrectly fail400. It also
counted all duplicates before parsing the first value; Rust rejects an
invalid first typed value before noticing a second duplicate.

Use the existing bounded already-decoded LWS fragment source and existing
checked length-aware `agent_video_integer` for this queue limit only.
Parse in arrival order, refuse a second known occurrence before parsing
its value, unknown keys ignored. No shared ingress/query decoder, path,
auth, registry, queue SQL, timing, ordering, state, or storage/model
behavior changed. Original clamp/default and current header bound remain.

Actual existing private PG18 dual-entry fixture:
```sh
python3 -B -u backend/c/tests/subtitle_task_queue_differential.py
```
Padded valid positive/signed zero/negative/max/min i64 produce the same
successful queue DTO as canonical limits (existing bounded moving-seconds
tolerance). Padded overflow, first malformed versus later duplicate,
valid padded duplicate, ignored repeated unknown fields. Old queue
regression preserves native/legacy state/timing, auth, lock/health and
unchanged synthetic DB. No route status promotion or production use.
