# Model Cache - Design Overview

Model Cache is a C++20 runtime with a layered architecture. The public surface is the ModelCache facade (include/model_cache/cache.hpp). Everything below it is a component with a clear responsibility and a small, explicit interface.

## Layers

- Identity (identity.hpp, digest.hpp): validated namespace/name/role/format/architecture identities and the authoritative SHA-256 content digest. Identity is a value type, never a pointer or a transient path.
- Canonical serialization (serialization.hpp): a strict, deterministic, length-prefixed wire format with bounded allocations and whole-stream validation. It drives manifest digests, compatibility keys, and persisted records.
- Compatibility (compatibility.hpp): canonical compatibility keys and strict matching.
- Storage (storage.hpp, detail/platform.hpp): the durable layer. It owns content-addressable backing objects (dedup by SHA-256) and atomic metadata files (artifact records, manifests, aliases), plus recovery and quarantine. All file writes are atomic: temp staging plus flush plus atomic commit/rename. A lock file gives the root to one cache at a time.
- Dependency graph (dependency.hpp): directed artifact dependencies with cycle rejection and transitive traversal in both directions.
- Observability (events.hpp, stats.hpp): a bounded event bus (callbacks never run under an internal lock) and atomic bounded statistics.
- Facade (cache.cpp): the thread-safe state machine. A single shared_mutex guards logical records, manifests, aliases, backing reference counts, and the dependency graph; read-heavy operations (lookup) run concurrently under the shared lock. Mutation is transactionally ordered: inspect, reserve, stage, hash, validate, commit, publish. Records are persisted atomically before publishing, so a failed transaction never corrupts prior state.

## Thread-safety and determinism

State mutation serializes under one shared_mutex; content-addressable writes serialize under a separate CAS mutex; the event bus uses its own lock. Callbacks are collected under the state lock and invoked only after it is released, so re-entrancy cannot deadlock. Unsubscribing waits for a callback that is running on another thread. Hashing for ingest, validate and verify happens without the state lock; close() waits for running ingests. Linearizable ordering is obtained with std::map/std::set (no unordered containers in observable results), so all public orderings and digests are deterministic.

## Bounded capacity

Configured limits (total bytes, object count, manifest count, dependency edges, metadata bytes, individual artifact size, staging bytes, concurrent ingests, aliases, subscriptions, event backlog, serialized message size, path length, metadata field size) are enforced explicitly. An ingest that would exceed the staging bytes or the number of concurrent ingests waits; everything else beyond a bound is refused. Admission evicts deterministically before admitting; when a bound cannot be met, admission is rejected rather than silently grown.

## Persistence format

Records carry a state version and strict readers. Malformed or truncated metadata is set aside in quarantine/ and never coerced; the cache does not open over files of a newer schema version. Before a record or manifest is written it is read back under the same bounds, so nothing is stored that could not be opened again. File names escape every byte outside a-z, 0-9, '.' and '-', which keeps names apart on file systems that ignore case; files an earlier version stored under another name are renamed when the cache opens.