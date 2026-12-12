# Management, monitoring and Web console

[Architecture](architecture.md) · [Protection policy](block-storage.md) · [Acceptance cases](system-verification.md) · [Roadmap](../ROADMAP.md)

The operator should be able to answer three questions quickly. **Can clients write? Is stored data still protected? What changed?** Serving I/O, redundancy and monitoring freshness are separate signals. A healthy management process gives no assurance about the underlying volume.

## Sources of truth

| Question | Authority | What a client should see |
| --- | --- | --- |
| Which device is in this slot? | Device inventory and verified stable identity | Member identity, location, capacity, ownership, last observation and mismatch reason |
| Is a volume writable? | Data path admission state and current mapping epoch | Read and write availability, protection level and exact reason for fencing |
| What should be configured? | Durable management configuration | Desired state and revision alongside observed state and its age |
| Is replacement complete? | Reconciled job record and committed protection-group membership | Last verified range, current phase, failure and permitted next actions |
| How has latency changed? | Historical metrics, with window and scrape freshness | Read and write percentiles, request count and gaps in the selected interval |

Bootstrap configuration and job records must be readable while an object volume is offline. An initial implementation can use a separate host-local durable control store. Specify its backup, restore and single-writer behavior before allowing configuration changes. Storage authority on disk takes precedence over an old controller snapshot.

## Management API and jobs

Start with read-only inventory and service health. A CLI and a Web console should use the same authenticated, versioned API. The browser holds no device handles and has no direct access to protection metadata. The names below describe proposed resources, with no deployed endpoints.

| Resource | Read model | Mutation boundary |
| --- | --- | --- |
| Devices | Stable ID, geometry, owner, health, current path | Claim or release an eligible identity after an ownership check |
| Pools and protection groups | Membership, capacity, protection policy and epoch | Create a group or request a replacement, rebuild or scrub |
| Volumes | Provisioned bytes, logical use, availability, owner and mapping revision | Create, attach or detach under exclusive ownership |
| Object service | Readiness, catalog generation, bucket counts and errors | Configure service lifecycle independently of volume initialization |
| Jobs and audit | Requester, target, expected revision, phase, progress, result and timestamps | Cancel only at an explicitly reversible boundary |

Authorize every request server-side. Separate viewer, operator and administrator capabilities. Deny access by default. Use encrypted authenticated transport, protect browser sessions against cross-site requests and redact credentials and object keys from logs. Restrict access to diagnostic endpoints. See [authorization guidance](https://cheatsheetseries.owasp.org/cheatsheets/Authorization_Cheat_Sheet.html) and the [Prometheus security model](https://prometheus.io/docs/operating/security/).

### A replacement request from the console

```mermaid
sequenceDiagram
    participant U as Operator
    participant C as Management API
    participant J as Durable job store
    participant B as Block service
    U->>C: Preview replacement with stable member IDs
    C->>B: Read ownership, epoch and geometry
    B-->>C: Current state and eligible actions
    C-->>U: Show source, destination and impact
    U->>C: Confirm expected revision and request ID
    C->>J: Persist authorized intent and audit record
    C-->>U: Return job ID
    C->>B: Recheck epoch and apply eligible step
    B-->>C: Return verified checkpoint or fence reason
    C->>J: Save progress and reconcile observed state
    U->>C: Read job state
```

Deduplicate on caller, operation and request ID. Reuse with a different payload is a conflict. Persist intent before side effects. Serialize conflicting jobs by target and check the epoch again at execution. After a crash, inspect actual membership and verified checkpoints before continuing. A timed-out browser request does not imply a failed job. A stale preview must be rejected. Keep an audit trail of accepted and rejected actions, including actor, time, target, expected revision and outcome.

## Metrics and alerts

Proposed integration uses Prometheus to scrape a read-only snapshot at `/metrics`. A collector publishes bounded counters and gauges without taking storage write locks. Alert rules evaluate observations. Notifications may go through Alertmanager. Storage decisions come from the live data path. An unavailable scraper must have no effect on committing a PUT.

| Proposed metric | Type | Meaning and bounded labels |
| --- | --- | --- |
| `leafstor_object_requests_total` | Counter | Completed requests by operation and result class |
| `leafstor_object_request_duration_seconds` | Histogram | End-to-end latency by operation, including failed completions |
| `leafstor_block_io_bytes_total` | Counter | Physical transfer bytes by direction, including mirrored copies |
| `leafstor_block_flush_duration_seconds` | Histogram | Volume flush latency by outcome |
| `leafstor_volume_writable` | Gauge | 1 when the volume accepts writes, 0 when fenced |
| `leafstor_pool_free_bytes` | Gauge | Capacity still available to provision in the pool |
| `leafstor_object_free_bytes` | Gauge | Free space inside the object-owned volume after reservations |
| `leafstor_protection_missing_members` | Gauge | Required in-sync members currently missing per group |
| `leafstor_rebuild_active` | Gauge | 1 while a group is actively copying, 0 while paused or idle |
| `leafstor_rebuild_verified_bytes` | Gauge | Verified progress for the group's active rebuild |
| `leafstor_integrity_errors_total` | Counter | Rejected reads by layer and cause |
| `leafstor_last_observation_timestamp_seconds` | Gauge | Last successful inventory refresh time for each component |

Use inventory-bounded volume, pool or group identifiers only where needed, with a series budget. Never label a metric with an object key, bucket name, tenant, user, request ID, job ID or raw error message. High-cardinality details belong in access-controlled diagnostics. Follow the [Prometheus naming](https://prometheus.io/docs/practices/naming/) and [instrumentation](https://prometheus.io/docs/practices/instrumentation/) guidance.

- **Notify the operator immediately** when a volume unexpectedly loses write authority, integrity failures rise or a protection group becomes ambiguous. Provide the affected scope and a safe inspection path.
- **Warn** on reduced redundancy, low free space, a stalled active rebuild or an aging observation. Separate a stalled rebuild from one deliberately paused.
- **Treat missing telemetry as unknown.** Show the last observation age, scrape status and outage duration. A missing time series never means zero errors. Thresholds and hold times require measured workload baselines.

### Object space observations

Start with bounded local counters. Publish a consistent snapshot with generation, capture time and last completed trace time. Partition exported volume bytes once, in order, into fixed anchors, reachable through the current root, reachable only through older slots or pins, staged or quarantined, retained pending validation, withheld for reserves, and ordinary free. Count a shared block in its first applicable class. Distinguish payload and metadata. Transfer a spent reserve to staging and then to its published owner. Sum the classes back to exported bytes. Pool-free bytes are separate.

Measure [allocation and reclamation](space-allocation.md) using the following proposed observations. Use fixed bins and bounded labels. A scrape never triggers a trace.

| Signal | Units and interpretation |
| --- | --- |
| Available, protected and reserved | Bytes per class. Split free data from free metadata. Report available aligned page count and emergency and compaction targets versus holdings. |
| Reclaimable and reclaimed | Newly unreachable bytes verified by a completed trace before reserve refill, then bytes actually returned to ordinary use. Report the last pass and cumulative totals. Untraced retirements are pending, with no guaranteed yield. |
| Free run shape | Largest eligible data run in bytes and current counts of maximal runs in power-of-two block bins. Join group edges for a volume-wide snapshot. Exclude grants and protected blocks. |
| Fragmentation | Report `1 − largest_run / eligible_data_bytes`, undefined when empty. Also report `Σ floor(run_blocks / k)` for disjoint target runs at `k = 1, 4, 256`. Count aligned metadata pages separately. |
| Extent count | Total descriptors divided by nonempty current objects, plus a distribution by bounded size class. Count empty objects separately. |
| Allocation latency | Histogram in seconds by request class and outcome. Include retries and time waiting for reclamation. Count groups and bitmap words inspected, fallbacks and failed reservations by reason. |
| Reclamation and compaction | Trace time, scan bytes, pending pin age, moved bytes/s, background IOPS, target runs gained after tracing and bytes written for data, metadata and slots. |
| Write amplification | Move-related volume bytes written per logical byte relocated, and all volume writes per committed user payload byte over the same interval. Report absolute bytes for zero denominators. Use [segment cleaning cost](space-model.md#reclamation-cleaning-and-restart) only for a segment cleaner. |
| Metadata cache | Hits divided by hits plus misses, by page type and operation. Count coalesced waiters separately. Report bytes resident, pinned and in staging. |

Flag depleted aligned reserves, rising fragmentation with failed requests and stalled reclamation separately. Treat stale or missing measurements as unknown. Changing watermarks, placement or maintenance budgets requires an authorized, revision-checked, replay-safe and audited configuration operation.

## Web console priorities

1. **Overview.** Show data availability, redundancy, capacity and observation age separately. Link a degraded volume to the affected group and devices.
2. **Device and volume inventory.** Display a traceable mapping from object volume to pool, group and physical members. Explain raw, protected, provisioned and object-free bytes with separate units and labels.
3. **Performance.** Plot request rate, latency, block traffic and flush cost with a time window. Distinguish missing samples from zero traffic.
4. **Jobs and events.** Display replacement impact, verified progress, restart state and an audit timeline. Start read-only. Enable actions after authorization and replay tests succeed.

A user can close the browser without terminating a job. A controller restart cannot turn an incomplete rebuild into a healthy mirror. The console should show failed dependencies and the observed reason for a disabled action.
