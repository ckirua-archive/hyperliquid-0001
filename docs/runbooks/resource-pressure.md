# Resource pressure and bounded backpressure

## Detection and symptoms

Trigger on `CentralEngineMemoryPressure`, `CentralEngineFileDescriptorPressure`, `CentralEngineQueueHigh`, `CentralEngineQueueOverflow`, `CentralEnginePendingBacklog`, `CentralEngineP99LatencyHigh`, `CentralEngineMetricsDeadman`, `central_queue_depth > 500`, `central_pending_requests > 256`, an increase in `central_queue_overflows_total` or `central_backpressure_rejections_total`, RSS above 281857229 bytes, open-FD ratio above 60%, or readiness closing under `internal_failure`/dependency pressure.

The engine unit limits are `MemoryHigh=384M`, `MemoryMax=512M`, `MemorySwapMax=0`, `TasksMax=64`, `LimitNOFILE=8192`, and `CPUQuota=100%`. Proxy limits are `MemoryHigh=192M`, `MemoryMax=256M`, `TasksMax=64`, `LimitNOFILE=4096`, and `CPUQuota=50%`. Admission is bounded by `HL_RATE_LIMIT=20`, `HL_BURST=20`, `HL_MAX_QUEUE_DEPTH=1000`, `HL_MAX_REQUEST_BYTES=65536`, `HL_MAX_RESPONSE_BYTES=4096`, and session timeouts in `/etc/central-engine/central-engine.env`.

## Immediate safe containment

1. Stop new ingress; do not raise limits:
   ```sh
   sudo systemctl stop central-engine-proxy.service
   test "$(systemctl show -p ActiveState --value central-engine-proxy.service)" = inactive
   curl --silent --show-error http://127.0.0.1:8081/ready || true
   ```
2. Leave `central-engine.service` running only if it remains live, holds its lease safely, and can drain/reconcile. If memory/OOM, FD exhaustion, audit/store failure, or lease risk exists, stop it with SIGTERM through systemd:
   ```sh
   sudo systemctl stop central-engine.service
   ```
3. Freeze deployment, test traffic, soak jobs, retries, and autoscaling/failover. Page service, host/platform, trading, and upstream owners.
4. Do not shed durable recovery work or ambiguous reservations. Backpressure is the safe behavior.

## Prerequisites

- Protected incident directory and access to host/cgroup metrics.
- Client/rate source inventory using bounded labels/hashes, not raw principals or order payloads.
- Proven single writer, healthy storage/audit/epoch mounts, and reconciliation owner before restart.

## Ordered diagnosis

1. Capture metrics and unit/cgroup status before restarting:
   ```sh
   sudo install -d -m 0700 "$IR"
   curl --silent --show-error http://127.0.0.1:8081/metrics >"$IR/metrics.txt" || true
   sudo systemctl status central-engine.service central-engine-proxy.service --no-pager >"$IR/status.txt"
   sudo systemctl show central-engine.service -p MemoryCurrent -p MemoryPeak -p TasksCurrent -p NRestarts -p OOMPolicy -p Result >"$IR/engine-resources.txt"
   sudo systemctl show central-engine-proxy.service -p MemoryCurrent -p MemoryPeak -p TasksCurrent -p NRestarts -p Result >"$IR/proxy-resources.txt"
   sudo journalctl -u central-engine.service -u central-engine-proxy.service --since '-30 min' --no-pager >"$IR/journal.txt"
   ```
2. Inspect processes without dumping environments or memory:
   ```sh
   systemctl show central-engine.service -p MainPID
   sudo lsof -p "$(systemctl show central-engine.service -p MainPID --value)" >"$IR/open-files.txt"
   ss -s >"$IR/socket-summary.txt"
   df -h /var/lib/central-engine/state /var/lib/central-engine-epoch >"$IR/space.txt"
   df -i /var/lib/central-engine/state /var/lib/central-engine-epoch >"$IR/inodes.txt"
   ```
3. Distinguish engine versus proxy, memory versus FD/task/CPU, admission queue versus recovery queue, host capacity versus dependency latency, and legitimate versus abusive client load.
4. Check `central_active_clients`, `central_pending_requests`, `central_queue_depth`, `central_recovery_queue_depth`, `central_upstream_latency_*`, `central_upstream_errors_total`, `central_observability_drops_total`, and end-to-end latency. Queue growth with upstream error/latency indicates dependency pressure; growth without it indicates admission or processing pressure.
5. Confirm store/audit/lease health and counts of `submit_armed`, `uncertain`, and `submission_unknown`. Any ambiguity requires `ambiguous-submission.md`.
6. Verify the deployed config retains the exact bounded keys without revealing other values:
   ```sh
   sudo grep -E '^(HL_RATE_LIMIT|HL_BURST|HL_MAX_QUEUE_DEPTH|HL_MAX_REQUEST_BYTES|HL_MAX_RESPONSE_BYTES|HL_HANDSHAKE_TIMEOUT_MS|HL_IDLE_TIMEOUT_MS|HL_PONG_TIMEOUT_MS|HL_MAX_SESSION_MS)=' /etc/central-engine/central-engine.env
   ```

## Recovery

1. Remove the source safely: disable the offending approved client at mTLS authorization/routing, repair the upstream/private-egress dependency, or free unrelated host capacity. Do not delete state, audit, WAL, epoch, or incident evidence.
2. Keep configured hard bounds. Any capacity/config change requires normal reviewed deployment plus risk/load validation; it is not incident mitigation.
3. If engine was stopped, start it alone with proxy closed and let bounded recovery/reconciliation complete:
   ```sh
   sudo systemctl start central-engine.service
   curl --silent --show-error http://127.0.0.1:8081/live
   curl --silent --show-error http://127.0.0.1:8081/ready
   ```
4. Observe queue, memory, FD, task, upstream, audit/store, lease, recovery, and latency metrics for a full incident window.
5. Start `central-engine-proxy.service` only after invariants hold. Reintroduce authorized traffic through normal rate limits; do not bypass them for catch-up.

## Verification and invariants

- `/ready` is HTTP 200, `central_ready == 1`, and metrics target is present; `/live` alone is insufficient.
- Queue is draining and remains below 500, pending requests below 256, with no new queue overflow/backpressure spike after controlled admission.
- Engine/proxy remain below their systemd limits, are not OOM-killed, and FD ratio remains below 60%.
- `central_store_healthy == 1`, `central_audit_healthy == 1`, `central_lease_held == 1`, lease lifetime >=15 seconds, and no full-fence/recovery/reconciliation invariant fails.
- No durable work was dropped, replayed, or acknowledged without transactional state/audit.

## Rollback and escalation

Rollback a suspected release through `deployment-rollback.md` while preserving DB and epoch. Escalate P1 for sustained pressure; P0 if OOM/store/audit/lease failure, duplicate submission, or acknowledged-outcome gap occurs. If headroom and bounded recovery cannot be proved, keep ingress closed.

## Evidence retention and redaction

Retain metric snapshots/deltas, cgroup/unit properties, sanitized FD/socket summaries, queue/upstream timelines, release/deployment ID, and containment decisions. Redact/hash client/principal labels and remove paths that expose tenancy. Do not collect `/proc/*/environ`, core dumps, process memory, credentials, TLS/signer material, provider responses, signed actions, or raw requests/responses.

## Forbidden actions

- Never raise `MemoryMax`, `LimitNOFILE`, `TasksMax`, queue/rate/frame/session bounds ad hoc; never enable swap or unbounded queues.
- Never kill -9 first, delete durable/recovery/audit data, drop uncertain work, or bypass backpressure.
- Never blind replay, force a lease, roll back epoch, bypass audit/readiness, expose health port 8081, or add public/plaintext/bearer fallback.
