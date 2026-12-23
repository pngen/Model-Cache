#include "model_cache/cache.hpp"

#include "model_cache/dependency.hpp"
#include "model_cache/detail/platform.hpp"
#include "model_cache/error.hpp"
#include "model_cache/storage.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>

namespace model_cache {

namespace {

using Fields = std::map<std::string, std::string>;
using PendingEvent = std::pair<EventType, Fields>;
using Hit = std::pair<const ArtifactRecord*, const GenerationRecord*>;

std::string logical_key(const std::string& ns, const std::string& name) { return ns + "/" + name; }
std::string node_key(const ArtifactId& id) { return logical_key(id.ns.str(), id.name); }

std::pair<std::string, std::string> split_logical(const std::string& key) {
  auto slash = key.find('/');
  if (slash == std::string::npos) fail(ErrorCode::invalid_identity, "malformed logical key: " + key);
  return {key.substr(0, slash), key.substr(slash + 1)};
}

// "ns/name#hex" names one content of ns/name.
std::optional<Digest> pin_of(const std::string& key) {
  if (!detail::ends_with_pin(key)) return std::nullopt;
  return Digest::from_hex(key.substr(key.size() - 64));
}

// The dependency graph is keyed by logical artifact ("ns/name"). A dependency
// written with a content pin is a dependency on that artifact.
std::vector<std::string> graph_keys(const std::vector<std::string>& keys) {
  std::set<std::string> out;
  for (const auto& k : keys) out.insert(detail::without_pin(k));
  return {out.begin(), out.end()};
}

std::uint64_t elapsed_ns(std::chrono::steady_clock::time_point since) {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - since).count());
}

void count(std::atomic<std::uint64_t>& counter, std::uint64_t n = 1) {
  counter.fetch_add(n, std::memory_order_relaxed);
}

// The attributes a request may constrain, checked the same way everywhere.
template <typename Req>
const char* mismatch(const ArtifactRecord& rec, const Req& req, const std::optional<ArtifactType>& type,
                     const std::optional<ArtifactRole>& role, bool compare_keys) {
  if (type && rec.type != *type) return "type mismatch";
  if (role && !(rec.role == *role)) return "role mismatch";
  if (req.version && !(rec.version == *req.version)) return "version mismatch";
  if (req.format && !(rec.format && *rec.format == *req.format)) return "format mismatch";
  if (req.architecture && !(rec.architecture && *rec.architecture == *req.architecture)) return "architecture mismatch";
  if (req.model) {
    auto m = rec.provenance.find("model");
    if (m == rec.provenance.end() || m->second != req.model->str()) return "model mismatch";
  }
  if (req.revision) {
    auto rv = rec.provenance.find("revision");
    if (rv == rec.provenance.end() || rv->second != req.revision->str()) return "revision mismatch";
  }
  if (compare_keys && !CompatibilityKey::compatible(req.compatibility, rec.compatibility)) return "incompatible";
  return nullptr;
}

const char* mismatch(const ArtifactRecord& rec, const LookupRequest& req, bool compare_keys) {
  if (const char* why = mismatch(rec, req, req.type, req.role, compare_keys)) return why;
  if (req.variant && !(rec.variant && *rec.variant == *req.variant)) return "variant mismatch";
  return nullptr;
}

std::string reasoning(const CompatibilityKey& asked, const ArtifactRecord& rec) {
  if (asked.empty()) return "no compatibility key was asked for";
  const auto unmet = rec.compatibility.unmet(asked);
  if (unmet.empty()) return "compatibility key matched";
  std::string out = "not enforced; differs in";
  for (const auto& d : unmet) out += " " + d;
  return out;
}

// Which of two candidates that both fit comes first.
bool preferred(const Hit& x, const Hit& y) {
  if (x.first->pinned != y.first->pinned) return x.first->pinned;
  if (x.first->updated_at != y.first->updated_at) return x.first->updated_at > y.first->updated_at;
  return x.first->logical_key() < y.first->logical_key();
}

std::optional<std::string> provenance_text(const ArtifactRecord& rec) {
  if (rec.provenance.empty()) return std::nullopt;
  std::string out;
  for (const auto& [k, v] : rec.provenance) {
    if (!out.empty()) out.push_back(';');
    out += k + "=" + v;
  }
  return out;
}

// What an artifact in this state is good for.
ReuseAction action_for(ValidationState s, bool allow_valid_only) {
  switch (s) {
    case ValidationState::VALID: return ReuseAction::REUSE_LOCAL;
    case ValidationState::QUARANTINED:
    case ValidationState::INVALID: return ReuseAction::REJECT_CORRUPT;
    case ValidationState::RETIRED: return ReuseAction::REJECT_POLICY;
    default: return allow_valid_only ? ReuseAction::REVALIDATE_REQUIRED : ReuseAction::REUSE_LOCAL;
  }
}

struct BackingInfo {
  std::uint64_t refcount = 0;
  std::uint64_t bytes = 0;
  bool present = false;   // the object is in the store, not lost or in quarantine
};

struct State {
  std::map<std::string, ArtifactRecord> artifacts;
  std::map<std::string, Manifest> manifests;
  std::map<std::string, std::string> aliases;
  std::map<Digest, BackingInfo> backings;
  DependencyGraph graph;
  std::uint64_t logical_bytes = 0;
  std::uint64_t physical_bytes = 0;
  std::uint64_t logical_count = 0;

  void recompute_accounting() {
    logical_bytes = 0;
    logical_count = artifacts.size();   // also those without a current content
    for (const auto& kv : artifacts) {
      const auto* gen = kv.second.current();
      if (gen) logical_bytes += gen->size;
    }
    physical_bytes = 0;
    for (const auto& b : backings) if (b.second.present) physical_bytes += b.second.bytes;
  }

  bool key_exists(const std::string& key) const {
    auto it = artifacts.find(detail::without_pin(key));
    if (it == artifacts.end()) return false;
    const auto pin = pin_of(key);
    return !pin || it->second.find_generation(*pin);
  }

  // Every member and every artifact a role names is there.
  bool complete(const Manifest& m) const {
    for (const auto& a : m.artifacts) if (!key_exists(a)) return false;
    for (const auto& r : m.roles) if (!key_exists(r.second)) return false;
    return true;
  }

  // Contents that somebody names by digest: they are not given up as old ones.
  std::set<std::pair<std::string, Digest>> pinned_contents() const {
    std::set<std::pair<std::string, Digest>> out;
    auto note = [&](const std::string& key) { if (auto p = pin_of(key)) out.insert({detail::without_pin(key), *p}); };
    for (const auto& kv : artifacts) for (const auto& d : kv.second.dependencies) note(d);
    for (const auto& kv : manifests) {
      for (const auto& a : kv.second.artifacts) note(a);
      for (const auto& r : kv.second.roles) note(r.second);
    }
    for (const auto& kv : aliases) note(kv.second);
    return out;
  }
};

Config validated(Config c) {
  validate_config(c);
  return c;
}
}  // namespace

struct ModelCache::Impl : State {
  Config config;
  Storage storage;
  EventBus events;
  Stats stats;

  mutable std::shared_mutex mu;   // State, and the metadata files
  std::mutex cas_mu;              // the object files

  std::uint64_t cache_generation = 0;
  std::uint64_t last_update = 0;

  // Ingests at work outside the state lock.
  std::mutex work_mu;
  std::condition_variable work_cv;
  std::atomic<bool> closed{false};
  std::uint64_t operations = 0;   // close() waits for these
  std::uint64_t writing = 0;      // hashing or writing right now
  std::uint64_t staged_bytes = 0;

  std::mutex hits_mu;
  std::map<std::string, std::uint64_t> hits;

  Impl(std::string root, Config cfg)
      : config(validated(std::move(cfg))),
        storage(std::move(root), config),
        events(config.limits.max_subscriptions, config.limits.max_event_backlog) {
    // MinGW sets a shared_mutex up at its first use, and that must not be a use by two
    // threads at once: one of them would go on without the lock.
    std::lock_guard<std::shared_mutex> first_use(mu);
  }

  void require_open() const {
    if (closed.load()) fail(ErrorCode::internal_error, "cache is closed");
  }

  // Later updates have later times, also within one millisecond and when the clock
  // was set back: the order of updates decides about eviction and preference.
  std::uint64_t next_update() { return last_update = std::max(platform::now_millis(), last_update + 1); }

  // Events raised while the state lock is held. They are emitted only after it has
  // been released.
  std::vector<PendingEvent> deferred;
  void raise(EventType type, Fields fields) { deferred.push_back({type, std::move(fields)}); }
  std::vector<PendingEvent> take_deferred() {
    std::vector<PendingEvent> out;
    out.swap(deferred);
    return out;
  }

  // Runs one change under the state lock. What it raised is emitted afterwards,
  // whether it succeeded or not: evictions before a failed write did happen. With
  // `later` the caller emits them.
  template <typename Fn>
  void change(Fn&& fn, std::vector<PendingEvent>* later = nullptr) {
    std::vector<PendingEvent> raised;
    std::exception_ptr error;
    {
      std::unique_lock<std::shared_mutex> lock(mu);
      require_open();
      try { fn(); } catch (...) { error = std::current_exception(); }
      raised = take_deferred();
    }
    if (later) *later = std::move(raised);
    else for (auto& ev : raised) events.emit(ev.first, std::move(ev.second));
    if (error) std::rethrow_exception(error);
  }

  std::map<std::string, ArtifactRecord>::iterator find_artifact(const ArtifactId& id) {
    auto it = artifacts.find(node_key(id));
    if (it == artifacts.end()) fail(ErrorCode::not_found, "artifact not found");
    return it;
  }
  static const GenerationRecord* chosen(const ArtifactRecord& rec, const ArtifactId& id) {
    return id.content_pin ? rec.find_generation(*id.content_pin) : rec.current();
  }
  static const GenerationRecord& require_generation(const ArtifactRecord& rec, const ArtifactId& id) {
    const auto* gen = chosen(rec, id);
    if (!gen) fail(ErrorCode::not_found, "generation not found");
    return *gen;
  }
  const ArtifactRecord* lookup_record(const ArtifactId& id) const {
    auto it = artifacts.find(node_key(id));
    if (it == artifacts.end()) return nullptr;
    if (id.content_pin && !it->second.find_generation(*id.content_pin)) return nullptr;
    return &it->second;
  }

  std::optional<std::string> location(const GenerationRecord& gen) const {
    if (!gen.backing_key) return std::nullopt;
    auto b = backings.find(gen.content_digest);
    if (b == backings.end() || !b->second.present) return std::nullopt;
    return storage.object_path(gen.content_digest);
  }

  // Durable first, then visible.
  void store(std::map<std::string, ArtifactRecord>::iterator it, ArtifactRecord updated) {
    storage.save_record(updated);
    it->second = std::move(updated);
  }

  void add_reference(const Digest& d, std::uint64_t bytes, bool present) {
    auto& b = backings[d];
    ++b.refcount;
    b.bytes = bytes;
    b.present = present;
  }

  void drop_references(const std::vector<Digest>& contents) {
    for (const auto& d : contents) {
      auto it = backings.find(d);
      if (it == backings.end()) continue;
      if (it->second.refcount > 0) --it->second.refcount;
      if (it->second.refcount == 0) {
        std::lock_guard<std::mutex> cg(cas_mu);
        storage.remove_object(d);   // one that is in use right now is left for gc()
        backings.erase(it);
      }
    }
  }

  void tell_dependents(const std::string& lk, const char* reason) {
    for (const auto& d : graph.dependents(lk))
      raise(EventType::DEPENDENCY_INVALIDATED, {{"key", d}, {"dependency", lk}, {"reason", reason}});
  }

  // The record goes first and its objects after it: whatever stops this half way
  // leaves an unreferenced object, never a record without its bytes.
  void drop_record(const std::string& lk) {
    auto it = artifacts.find(lk);
    if (it == artifacts.end()) return;
    auto [ns, name] = split_logical(lk);
    storage.remove_record(ns, name);
    std::vector<Digest> contents;
    for (const auto& g : it->second.generations) if (g.backing_key) contents.push_back(g.content_digest);
    artifacts.erase(it);
    drop_references(contents);
    // What depends on it keeps saying so; it may come back.
    graph.set_dependencies(lk, {});
    { std::lock_guard<std::mutex> hg(hits_mu); hits.erase(lk); }
    check_manifests(lk);
    tell_dependents(lk, "removed");
    recompute_accounting();
  }

  // A manifest that lists something that is gone is no longer a complete collection.
  void check_manifests(const std::string& lk) {
    for (auto& kv : manifests) {
      Manifest& m = kv.second;
      if (m.validation != ValidationState::VALID || complete(m)) continue;
      m.validation = ValidationState::INVALID;
      try { storage.save_manifest(m); } catch (...) { /* found again when the cache is opened */ }
      raise(EventType::MANIFEST_INVALIDATED, {{"key", kv.first}, {"missing", lk}});
    }
  }

  void drop_generation(const std::string& lk, std::uint64_t number) {
    auto it = artifacts.find(lk);
    if (it == artifacts.end()) return;
    const GenerationRecord* gen = it->second.find_generation(number);
    if (!gen) return;
    const std::vector<Digest> contents(gen->backing_key ? 1 : 0, gen->content_digest);
    ArtifactRecord updated = it->second;
    std::erase_if(updated.generations, [&](const GenerationRecord& g) { return g.generation == number; });
    store(it, std::move(updated));
    drop_references(contents);
    recompute_accounting();
  }

  // The bytes leave the object store, and every generation that refers to them goes
  // with them: none may go on saying VALID. Memory always gets the new state; a
  // failure to store part of it is reported at the end.
  void quarantine_backing(const Digest& d, const std::string& reason) {
    std::exception_ptr failure;
    {
      std::lock_guard<std::mutex> cg(cas_mu);
      try { storage.quarantine_object(d, reason); } catch (...) { failure = std::current_exception(); }
    }
    for (auto& kv : artifacts) {
      ArtifactRecord updated = kv.second;
      bool changed = false;
      for (auto& g : updated.generations) {
        if (!g.backing_key || g.content_digest != d) continue;
        if (g.validation == ValidationState::QUARANTINED || g.validation == ValidationState::RETIRED) continue;
        g.validation = ValidationState::QUARANTINED;
        changed = true;
      }
      if (!changed) continue;
      try { storage.save_record(updated); } catch (...) { if (!failure) failure = std::current_exception(); }
      kv.second = std::move(updated);
      raise(EventType::ARTIFACT_QUARANTINED, {{"key", kv.first}, {"reason", reason}});
      tell_dependents(kv.first, "quarantined");
    }
    auto b = backings.find(d);
    if (b != backings.end()) b->second.present = false;
    count(stats.quarantine_events);
    recompute_accounting();
    if (failure) std::rethrow_exception(failure);
  }

  // Works out what to give up for new content, on a copy of the accounting. When no
  // set of evictions makes room, nothing is given up at all.
  class Planner {
   public:
    Planner(const Impl& im, std::string writing_key, const std::vector<std::string>& deps)
        : im_(im), writing_(std::move(writing_key)), phys_(im.physical_bytes), count_(im.logical_count) {
      for (const auto& d : deps) {
        keep_.insert(detail::without_pin(d));
        if (auto p = pin_of(d)) keep_contents_.insert({detail::without_pin(d), *p});
      }
      for (const auto& b : im.backings) refs_[b.first] = b.second.refcount;
      for (const auto& kv : im.artifacts) if (evictable(kv.first)) queue_.insert({kv.second.updated_at, kv.first});
    }

    std::uint64_t bytes() const { return phys_; }
    std::uint64_t artifacts() const { return count_; }
    bool referenced(const Digest& d) const { auto r = refs_.find(d); return r != refs_.end() && r->second > 0; }

    // Content that newer content of the same artifact replaced, oldest first. The
    // artifact being written loses its present content the same way.
    template <typename Done>
    void give_up_old_contents(const Digest& incoming, Done&& done) {
      auto pinned = im_.pinned_contents();
      pinned.insert(keep_contents_.begin(), keep_contents_.end());
      std::vector<std::tuple<std::uint64_t, std::string, std::uint64_t, Digest>> old;
      for (const auto& kv : im_.artifacts) {
        if (kv.second.pinned) continue;
        const auto* cur = kv.second.current();
        for (const auto& g : kv.second.generations) {
          if (!g.backing_key || g.content_digest == incoming || pinned.count({kv.first, g.content_digest})) continue;
          if (&g == cur && kv.first != writing_) continue;
          old.push_back({g.created_at, kv.first, g.generation, g.content_digest});
        }
      }
      std::sort(old.begin(), old.end());
      for (const auto& [t, key, number, d] : old) {
        (void)t;
        if (done()) return;
        release(d);
        generations.push_back({key, number});
      }
    }

    // Whole artifacts, least recently updated first. Giving up one that others
    // depended on last makes its dependencies candidates too.
    template <typename Done>
    void give_up_artifacts(Done&& done) {
      while (!done() && !queue_.empty()) {
        const std::string key = queue_.begin()->second;
        queue_.erase(queue_.begin());
        for (const auto& d : contents(key)) release(d);
        if (count_ > 0) --count_;
        planned_.insert(key);
        victims.push_back(key);
        for (const auto& dep : im_.graph.dependencies(key))
          if (planned_.count(dep) == 0 && evictable(dep)) queue_.insert({im_.artifacts.at(dep).updated_at, dep});
      }
    }

    // An artifact whose bytes all stay, because others share them, need not go when
    // the rest makes enough room.
    template <typename Done>
    void spare(Done&& done) {
      for (std::size_t i = victims.size(); i-- > 0;) {
        const std::string key = victims[i];
        bool needed = false;
        for (const auto& dep : im_.graph.dependencies(key)) needed = needed || planned_.count(dep) != 0;
        for (const auto& d : contents(key)) needed = needed || !referenced(d);
        if (needed) continue;
        ++count_;
        if (!done()) { --count_; continue; }
        for (const auto& d : contents(key)) ++refs_[d];
        planned_.erase(key);
        victims.erase(victims.begin() + static_cast<std::ptrdiff_t>(i));
      }
    }

    std::vector<std::pair<std::string, std::uint64_t>> generations;
    std::vector<std::string> victims;

   private:
    bool evictable(const std::string& key) const {
      auto it = im_.artifacts.find(key);
      if (it == im_.artifacts.end() || it->second.pinned || key == writing_ || keep_.count(key)) return false;
      for (const auto& d : im_.graph.dependents(key)) if (planned_.count(d) == 0) return false;
      return true;
    }
    // Without the generations already planned to go.
    std::vector<Digest> contents(const std::string& key) const {
      std::vector<Digest> out;
      for (const auto& g : im_.artifacts.at(key).generations) {
        if (!g.backing_key) continue;
        if (std::find(generations.begin(), generations.end(), std::make_pair(key, g.generation)) != generations.end()) continue;
        out.push_back(g.content_digest);
      }
      return out;
    }
    void release(const Digest& d) {
      auto r = refs_.find(d);
      if (r == refs_.end() || r->second == 0 || --r->second != 0) return;
      const auto& b = im_.backings.at(d);
      if (b.present) phys_ -= std::min(phys_, b.bytes);
    }

    const Impl& im_;
    std::string writing_;
    std::set<std::string> keep_;   // what the new content depends on
    std::set<std::pair<std::string, Digest>> keep_contents_;
    std::map<Digest, std::uint64_t> refs_;
    std::uint64_t phys_;
    std::uint64_t count_;
    std::set<std::pair<std::uint64_t, std::string>> queue_;
    std::set<std::string> planned_;
  };

  // Makes room for `size` bytes of content `d` written for `lk`. False when there is
  // none. `replaced` receives the generations of lk itself that have to go with the
  // write.
  bool make_room(const Digest& d, std::uint64_t size, const std::string& lk, const std::vector<std::string>& deps,
                 std::set<std::uint64_t>& replaced) {
    const auto& lim = config.limits;
    // The write adds an artifact only when lk is not there yet.
    const std::uint64_t extra_count = artifacts.count(lk) ? 0 : 1;
    // Planning walks the whole cache: only done when the content does not fit as it is.
    {
      auto b = backings.find(d);
      const std::uint64_t extra = (b != backings.end() && b->second.present) ? 0 : size;
      if (extra <= lim.max_total_bytes && physical_bytes <= lim.max_total_bytes - extra &&
          logical_count + extra_count <= lim.max_object_count) return true;
    }
    Planner plan(*this, lk, deps);
    auto fits_bytes = [&]() {
      auto b = backings.find(d);
      const bool there = b != backings.end() && b->second.present && plan.referenced(d);
      const std::uint64_t extra = there ? 0 : size;
      return extra <= lim.max_total_bytes && plan.bytes() <= lim.max_total_bytes - extra;
    };
    auto fits = [&]() { return fits_bytes() && plan.artifacts() + extra_count <= lim.max_object_count; };
    raise(EventType::CAPACITY_HIGH, {{"key", lk}, {"bytes", std::to_string(physical_bytes)},
                                     {"capacity", std::to_string(lim.max_total_bytes)}});
    plan.give_up_old_contents(d, fits_bytes);
    plan.give_up_artifacts(fits);
    if (!fits()) return false;
    plan.spare(fits);

    const std::set<std::string> going(plan.victims.begin(), plan.victims.end());
    for (const auto& [key, number] : plan.generations) {
      if (key == lk) replaced.insert(number);
      else if (going.count(key) == 0) drop_generation(key, number);
    }
    for (const auto& key : plan.victims) evict_one(key);
    return true;
  }

  void evict_one(const std::string& key) {
    drop_record(key);
    count(stats.artifacts_evicted);
    raise(EventType::ARTIFACT_EVICTED, {{"key", key}});
  }

  // Builds the state the stored files describe. Changes nothing visible.
  State build(StoredState stored) {
    State s;
    for (auto& rec : stored.records) {
      const std::string key = rec.logical_key();
      s.artifacts[key] = std::move(rec);
    }
    // A generation whose backing was quarantined or is otherwise missing must never
    // be served as valid, and one that could not be read has to be checked again.
    for (auto& kv : s.artifacts) {
      bool changed = false;
      for (auto& gen : kv.second.generations) {
        if (!gen.backing_key) continue;
        const Digest& d = gen.content_digest;
        auto& b = s.backings[d];
        if (b.refcount++ == 0) { b.bytes = gen.size; b.present = storage.object_exists(d); }
        if (gen.validation != ValidationState::VALID) continue;
        if (!b.present) { gen.validation = ValidationState::QUARANTINED; changed = true; }
        else if (stored.unreadable.count(d)) { gen.validation = ValidationState::STALE; changed = true; }
      }
      if (changed) { try { storage.save_record(kv.second); } catch (const Error&) { /* found again next time */ } }
      s.graph.set_dependencies(kv.first, graph_keys(kv.second.dependencies));
      last_update = std::max(last_update, kv.second.updated_at);
    }
    for (auto& m : stored.manifests) {
      // A manifest is VALID only while everything it lists is present.
      if (m.validation == ValidationState::VALID && !s.complete(m)) {
        m.validation = ValidationState::INVALID;
        try { storage.save_manifest(m); } catch (const Error&) { /* found again next time */ }
      }
      const std::string key = m.canonical_key();
      s.manifests[key] = std::move(m);
    }
    s.aliases = std::move(stored.aliases);
    s.recompute_accounting();
    return s;
  }

  // An ingest at work. close() waits until none is left.
  class Operation {
   public:
    explicit Operation(Impl& im) : im_(im) {
      std::lock_guard<std::mutex> g(im_.work_mu);
      im_.require_open();
      ++im_.operations;
    }
    ~Operation() {
      { std::lock_guard<std::mutex> g(im_.work_mu); --im_.operations; }
      im_.work_cv.notify_all();
    }
    Operation(const Operation&) = delete;
    Operation& operator=(const Operation&) = delete;
   private:
    Impl& im_;
  };

  // One of the configured number of places for hashing and writing.
  class Place {
   public:
    Place(Impl& im, std::uint64_t bytes) : im_(im), bytes_(bytes) {
      const auto& lim = im_.config.limits;
      std::unique_lock<std::mutex> g(im_.work_mu);
      im_.work_cv.wait(g, [&] {
        return im_.writing < lim.max_concurrent_ingests && im_.staged_bytes <= lim.max_staging_bytes - bytes_;
      });
      ++im_.writing;
      im_.staged_bytes += bytes_;
    }
    ~Place() {
      { std::lock_guard<std::mutex> g(im_.work_mu); --im_.writing; im_.staged_bytes -= bytes_; }
      im_.work_cv.notify_all();
    }
    Place(const Place&) = delete;
    Place& operator=(const Place&) = delete;
   private:
    Impl& im_;
    std::uint64_t bytes_;
  };

  std::uint64_t note_hit(const std::string& lk) {
    std::lock_guard<std::mutex> g(hits_mu);
    return ++hits[lk];
  }

  void ingest(const ArtifactId& id, const IngestSpec& spec, const std::uint8_t* data, std::size_t size,
              IngestResult& res, std::vector<PendingEvent>& raised);
  void commit(const std::string& lk, const ArtifactId& id, const IngestSpec& spec, const std::uint8_t* data,
              std::size_t size, IngestResult& res);
  LookupResult lookup_once(const LookupRequest& req, std::vector<PendingEvent>& raised);
  ExplainResult explain(const LookupRequest& req, const std::optional<std::string>& only) const;
};

// ---------------------------------------------------------------------------
// construction / lifecycle
// ---------------------------------------------------------------------------
ModelCache::ModelCache(std::string root, Config config)
    : impl_(std::make_unique<Impl>(std::move(root), std::move(config))) {
  auto& im = *impl_;
  im.storage.lock_root(im.config.root_wait_ms);
  StoredState found = im.storage.recover();
  const Fields fields = {{"records", std::to_string(found.records.size())},
                         {"set_aside", std::to_string(found.set_aside.size())},
                         {"corrupt", std::to_string(found.corrupt_objects)},
                         {"orphans", std::to_string(found.orphans_removed)}};
  count(im.stats.corruption_detections, found.corrupt_objects);
  static_cast<State&>(im) = im.build(std::move(found));
  count(im.stats.recoveries);
  im.events.emit(EventType::RECOVERY_COMPLETED, fields);
}

ModelCache::~ModelCache() { close(); }

const Config& ModelCache::config() const noexcept { return impl_->config; }
const std::string& ModelCache::root() const noexcept { return impl_->storage.root(); }

void ModelCache::close() {
  if (!impl_) return;
  auto& im = *impl_;
  {
    std::unique_lock<std::mutex> g(im.work_mu);
    im.closed = true;
    im.work_cv.wait(g, [&] { return im.operations == 0; });
  }
  // Whoever holds the lock now finishes; whoever takes it later finds the cache closed.
  std::unique_lock<std::shared_mutex> g(im.mu);
  im.storage.unlock_root();
}

// ---------------------------------------------------------------------------
// ingest
// ---------------------------------------------------------------------------
IngestResult ModelCache::ingest(const ArtifactId& id, const IngestSpec& spec,
                                const std::uint8_t* data, std::size_t size) {
  auto& im = *impl_;
  const auto started = std::chrono::steady_clock::now();
  IngestResult res;
  res.artifact_key = node_key(id);
  res.size = size;
  im.require_open();
  if (!data && size != 0) fail(ErrorCode::invalid_argument, "no data given");
  if (size > im.config.limits.max_artifact_size)
    fail(ErrorCode::invalid_argument, "artifact exceeds max_artifact_size");
  if (size > im.config.limits.max_staging_bytes)
    fail(ErrorCode::capacity_exceeded, "artifact exceeds max_staging_bytes");
  im.events.emit(EventType::ARTIFACT_INGEST_STARTED, {{"key", res.artifact_key}, {"type", to_string(spec.type)}});
  // The events go out when the ingest is over: a subscriber may close the cache,
  // and close() waits for running ingests.
  std::vector<PendingEvent> raised;
  std::exception_ptr error;
  try { im.ingest(id, spec, data, size, res, raised); } catch (...) { error = std::current_exception(); }
  for (auto& ev : raised) im.events.emit(ev.first, std::move(ev.second));
  if (error) std::rethrow_exception(error);
  if (!res.admitted) {
    count(im.stats.artifacts_rejected);
    im.events.emit(EventType::ARTIFACT_REJECTED, {{"key", res.artifact_key}, {"reason", res.rejection_reason}});
  }
  im.stats.record_ingest_latency(elapsed_ns(started));
  return res;
}

void ModelCache::Impl::ingest(const ArtifactId& id, const IngestSpec& spec, const std::uint8_t* data,
                              std::size_t size, IngestResult& res, std::vector<PendingEvent>& raised) {
  Operation operation(*this);
  bool wrote = false;
  // An object this call wrote and that nothing refers to is this call's to take
  // back. A backing that other artifacts share is never touched here.
  auto take_back = [&](bool quarantine) {
    if (!wrote) return;
    std::unique_lock<std::shared_mutex> lock(mu);
    // One in quarantine shares nothing: its bytes do not come back this way.
    const auto b = backings.find(res.digest);
    if (b != backings.end() && b->second.present) return;
    std::lock_guard<std::mutex> cg(cas_mu);
    if (quarantine) storage.quarantine_object(res.digest, "external_validation_failed");
    else storage.remove_object(res.digest);
  };
  {
    Place place(*this, size);
    res.digest = sha256(data, size);
    if ((spec.expected_digest && *spec.expected_digest != res.digest) ||
        (id.content_pin && *id.content_pin != res.digest) ||
        (spec.expected_size != 0 && spec.expected_size != size)) {
      res.rejection_reason = spec.expected_size != 0 && spec.expected_size != size ? "expected size mismatch"
                                                                                   : "expected digest mismatch";
      res.validation = ValidationState::INVALID;
      count(stats.validation_failures);
      return;
    }
    if (size > config.limits.max_total_bytes) {
      res.rejection_reason = "capacity exceeded and non-evictable";
      return;
    }
    std::lock_guard<std::mutex> cg(cas_mu);
    wrote = storage.write_object(res.digest, data, size);
  }
  res.new_backing = wrote;
  try {
    // The caller's validator runs with no lock held.
    if (spec.validation_mode == ValidationMode::External &&
        !(spec.external_validator && spec.external_validator(res.digest, size))) {
      take_back(true);
      res.rejection_reason = spec.external_validator ? "external validator rejected" : "no external validator given";
      res.validation = ValidationState::QUARANTINED;
      count(stats.validation_failures);
      return;
    }
    change([&] { commit(node_key(id), id, spec, data, size, res); }, &raised);
  } catch (...) {
    try { take_back(false); } catch (...) { /* gc() finds it */ }
    throw;
  }
  if (!res.admitted) take_back(false);
}

// Decides and commits under the state lock.
void ModelCache::Impl::commit(const std::string& lk, const ArtifactId& id, const IngestSpec& spec,
                              const std::uint8_t* data, std::size_t size, IngestResult& res) {
  // Declared dependencies must not close a cycle, and the graph is bounded.
  const std::vector<std::string> deps = graph_keys(spec.dependencies);
  for (const auto& d : deps) {
    if (d == lk || graph.ancestors(d).count(lk) != 0) { res.rejection_reason = "dependency cycle"; return; }
  }
  if (graph.edge_count() - graph.dependencies(lk).size() + deps.size() > config.limits.max_dependency_edges) {
    res.rejection_reason = "dependency edge bound exceeded";
    return;
  }
  std::set<std::uint64_t> replaced;
  if (!make_room(res.digest, size, lk, spec.dependencies, replaced)) {
    res.rejection_reason = "capacity exceeded and non-evictable";
    return;
  }
  // The object was written before the state lock was taken. Whatever removed it in
  // between (gc, an eviction, making room just now), it is put back before a record
  // points at it.
  if (!storage.object_exists(res.digest)) {
    std::lock_guard<std::mutex> cg(cas_mu);
    storage.write_object(res.digest, data, size);
  }

  auto it = artifacts.find(lk);
  ArtifactRecord updated;
  if (it != artifacts.end()) updated = it->second;
  const std::uint64_t now = next_update();
  if (it == artifacts.end()) {
    updated.ns = id.ns.str();
    updated.name = id.name;
    updated.created_at = now;
  }
  // What describes the artifact follows the ingest that wrote it last.
  updated.type = spec.type; updated.role = spec.role; updated.version = spec.version;
  updated.variant = spec.variant; updated.format = spec.format; updated.architecture = spec.architecture;
  updated.compatibility = spec.compatibility; updated.source_uri = spec.source_uri;
  updated.dependencies = spec.dependencies;
  updated.provenance = spec.provenance;
  if (spec.model) updated.provenance["model"] = spec.model->str();
  if (spec.revision) updated.provenance["revision"] = spec.revision->str();
  updated.updated_at = now;

  std::vector<Digest> released;
  std::erase_if(updated.generations, [&](const GenerationRecord& g) {
    if (replaced.count(g.generation) == 0) return false;
    if (g.backing_key) released.push_back(g.content_digest);
    return true;
  });

  GenerationRecord* cur = updated.current();
  const bool same = cur && cur->content_digest == res.digest;
  bool new_reference = true;
  if (same) {
    // The bytes were just hashed and are in place again: a generation that had been
    // quarantined or invalidated is usable again. A retired one stays retired.
    if (cur->validation != ValidationState::RETIRED) cur->validation = ValidationState::VALID;
    new_reference = !cur->backing_key;
    cur->backing_key = res.digest.hex();
  } else {
    for (auto& g : updated.generations) g.current = false;
    GenerationRecord gen;
    gen.generation = ++updated.current_generation;
    gen.content_digest = res.digest;
    gen.size = size;
    gen.validation = ValidationState::VALID;
    gen.backing_key = res.digest.hex();
    gen.current = true;
    gen.created_at = now;
    updated.generations.push_back(std::move(gen));
    cur = updated.current();
  }
  res.generation = cur->generation;
  res.validation = cur->validation;

  storage.save_record(updated);   // durable first, then visible
  artifacts[lk] = std::move(updated);
  const bool shared = backings.count(res.digest) != 0;
  if (new_reference) add_reference(res.digest, size, true);
  else backings[res.digest].present = true;
  drop_references(released);
  graph.set_dependencies(lk, deps);
  recompute_accounting();

  res.admitted = true;
  res.dedup = shared || !res.new_backing;
  res.backing_location = storage.object_path(res.digest);
  res.bytes_ingested = size;
  res.bytes_deduplicated = res.dedup ? size : 0;
  count(stats.artifacts_admitted);
  count(stats.bytes_ingested, size);
  count(stats.bytes_deduplicated, res.bytes_deduplicated);
  raise(EventType::ARTIFACT_VALIDATED, {{"key", lk}, {"gen", std::to_string(res.generation)}});
  raise(EventType::ARTIFACT_ADMITTED, {{"key", lk}, {"gen", std::to_string(res.generation)},
                                       {"dedup", res.dedup ? "true" : "false"}});
}

IngestResult ModelCache::ingest_file(const ArtifactId& id, const IngestSpec& spec,
                                     const std::string& path) {
  const auto data = platform::read_file(path, impl_->config.limits.max_artifact_size);
  return ingest(id, spec, data.data(), data.size());
}

IngestResult ModelCache::ingest_stream(const ArtifactId& id, const IngestSpec& spec,
                                       StreamReadFn reader) {
  if (!reader) fail(ErrorCode::invalid_argument, "no stream reader given");
  std::vector<std::uint8_t> buf;
  std::vector<std::uint8_t> chunk(256 * 1024);
  while (const std::size_t n = reader(chunk.data(), chunk.size())) {
    if (n > chunk.size()) fail(ErrorCode::invalid_argument, "stream reader returned more than it was given room for");
    if (n > impl_->config.limits.max_artifact_size - buf.size())
      fail(ErrorCode::capacity_exceeded, "stream exceeds max_artifact_size");
    buf.insert(buf.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(n));
  }
  return ingest(id, spec, buf.data(), buf.size());
}

// ---------------------------------------------------------------------------
// lookup
// ---------------------------------------------------------------------------
bool ModelCache::exists(const ArtifactId& id) const {
  std::shared_lock<std::shared_mutex> g(impl_->mu);
  impl_->require_open();
  return impl_->lookup_record(id) != nullptr;
}

LookupResult ModelCache::Impl::lookup_once(const LookupRequest& req, std::vector<PendingEvent>& raised) {
  LookupResult out;
  std::shared_lock<std::shared_mutex> g(mu);
  require_open();
  std::vector<Hit> found;
  if (req.id) {
    const auto* rec = lookup_record(*req.id);
    const auto* gen = rec ? chosen(*rec, *req.id) : nullptr;
    if (gen) {
      if (const char* why = mismatch(*rec, req, config.enforce_compatibility)) out.rejected.push_back({rec->logical_key(), why});
      else found.push_back({rec, gen});
    }
  } else {
    for (const auto& kv : artifacts) {
      const auto& rec = kv.second;
      if ((req.type && rec.type != *req.type) || (req.role && !(rec.role == *req.role))) continue;
      const auto* gen = rec.current();
      if (!gen) continue;
      if (const char* why = mismatch(rec, req, config.enforce_compatibility)) out.rejected.push_back({kv.first, why});
      else if (req.require_valid && gen->validation != ValidationState::VALID)
        out.rejected.push_back({kv.first, std::string("validation ") + to_string(gen->validation)});
      else found.push_back({&rec, gen});
    }
    std::sort(found.begin(), found.end(), preferred);
  }
  count(stats.incompatible_candidates, out.rejected.size());
  if (found.empty()) {
    out.compatibility_reasoning = out.rejected.empty() ? "no candidate" : "every candidate was rejected";
    raised.push_back({EventType::CACHE_MISS, {{"key", req.id ? req.id->canonical() : std::string("*")}}});
    return out;
  }
  const auto& [rec, gen] = found.front();
  out.found = true;
  out.artifact_key = rec->logical_key();
  out.validation = gen->validation;
  out.valid = gen->validation == ValidationState::VALID;
  out.generation = gen->generation;
  out.size = gen->size;
  out.content_digest = gen->content_digest;
  if (req.resolve_content) out.backing_location = location(*gen);
  out.dependencies = rec->dependencies;
  out.provenance = provenance_text(*rec);
  out.compatibility_reasoning = reasoning(req.compatibility, *rec);
  for (std::size_t i = 1; i < found.size(); ++i) out.variants.push_back(found[i].first->logical_key());
  raised.push_back({EventType::CACHE_HIT, {{"key", out.artifact_key}}});
  return out;
}

LookupResult ModelCache::lookup(const LookupRequest& req) const {
  auto& im = *impl_;
  const auto started = std::chrono::steady_clock::now();
  count(im.stats.lookups);
  LookupResult out;
  std::vector<PendingEvent> raised;
  for (;;) {
    raised.clear();
    out = im.lookup_once(req, raised);
    if (!im.config.verify_on_lookup || !out.found || !out.valid) break;
    // Hashing takes no lock. Content that is not what it should be is quarantined,
    // and the lookup starts again without it.
    const ObjectState state = im.storage.check_object(*out.content_digest);
    if (state == ObjectState::intact) break;
    if (state == ObjectState::unreadable)
      fail(ErrorCode::io_failure, "cannot read the content of " + out.artifact_key);
    auto [ns, name] = split_logical(out.artifact_key);
    try { const_cast<ModelCache*>(this)->validate(ArtifactId(ArtifactNamespace(ns), name, *out.content_digest)); }
    catch (const Error& e) { if (e.code() != ErrorCode::not_found) throw; }   // it went away meanwhile
  }
  if (out.found) {
    out.hit_count = im.note_hit(out.artifact_key);
    count(im.stats.hits);
    if (!req.id) count(im.stats.compatible_hits);
  } else {
    count(im.stats.misses);
  }
  im.stats.record_lookup_latency(elapsed_ns(started));
  for (auto& ev : raised) im.events.emit(ev.first, std::move(ev.second));
  return out;
}

std::optional<ArtifactRecord> ModelCache::record(const ArtifactId& id) const {
  std::shared_lock<std::shared_mutex> g(impl_->mu);
  impl_->require_open();
  const auto* rec = impl_->lookup_record(id);
  if (!rec) return std::nullopt;
  return *rec;
}

std::vector<std::string> ModelCache::list(const std::optional<ArtifactType>& type) const {
  std::shared_lock<std::shared_mutex> g(impl_->mu);
  impl_->require_open();
  std::vector<std::string> out;
  for (const auto& kv : impl_->artifacts) if (!type || kv.second.type == *type) out.push_back(kv.first);
  return out;
}

// ---------------------------------------------------------------------------
// reuse planning
// ---------------------------------------------------------------------------
ReusePlan ModelCache::reuse_plan(const ReuseRequest& req) const {
  auto& im = *impl_;
  ReusePlan plan;
  {
    // The records are read under the lock from start to finish: nothing found
    // here is looked at after the lock is gone.
    std::shared_lock<std::shared_mutex> g(im.mu);
    im.require_open();
    std::vector<Hit> candidates;
    for (const auto& kv : im.artifacts) {
      const auto& rec = kv.second;
      if (req.logical_key && kv.first != *req.logical_key) continue;
      if (rec.type != req.type || !(rec.role == req.role)) continue;
      const auto* gen = rec.current();
      if (!gen) continue;
      if (const char* why = mismatch(rec, req, std::nullopt, std::nullopt, im.config.enforce_compatibility)) {
        plan.rejected.push_back({kv.first, why});
        continue;
      }
      candidates.push_back({&rec, gen});
      plan.candidates.push_back(kv.first);
    }
    count(im.stats.incompatible_candidates, plan.rejected.size());
    if (candidates.empty()) {
      plan.action = ReuseAction::FETCH_REQUIRED;
      plan.compatibility_reasoning = "no candidate matched type/role/compatibility";
      return plan;
    }
    // A reusable candidate always comes before one that is not: a corrupt or
    // unvalidated artifact never hides one that can be used.
    std::sort(candidates.begin(), candidates.end(), [](const Hit& x, const Hit& y) {
      const bool xv = x.second->validation == ValidationState::VALID;
      const bool yv = y.second->validation == ValidationState::VALID;
      if (xv != yv) return xv;
      const bool xr = action_for(x.second->validation, true) == ReuseAction::REVALIDATE_REQUIRED;
      const bool yr = action_for(y.second->validation, true) == ReuseAction::REVALIDATE_REQUIRED;
      if (xr != yr) return xr;
      return preferred(x, y);
    });
    const auto& [rec, gen] = candidates.front();
    plan.compatibility_reasoning = reasoning(req.compatibility, *rec);
    plan.validation = gen->validation;
    plan.generation = gen->generation;
    plan.size = gen->size;
    plan.content_digest = gen->content_digest;
    plan.dependencies = rec->dependencies;
    plan.artifact_key = rec->logical_key();
    plan.action = action_for(gen->validation, req.allow_valid_only);
    if (plan.action == ReuseAction::REUSE_LOCAL) {
      plan.backing_location = im.location(*gen);
      plan.bytes_reusable = gen->size;
      count(im.stats.bytes_reused, gen->size);
    } else {
      plan.rejected.push_back({*plan.artifact_key, std::string("validation state ") + to_string(gen->validation)});
    }
  }
  if (plan.action == ReuseAction::REUSE_LOCAL) im.events.emit(EventType::ARTIFACT_REUSED, {{"key", *plan.artifact_key}});
  return plan;
}

std::vector<std::string> ModelCache::variants(const ArtifactId& id) const {
  std::shared_lock<std::shared_mutex> g(impl_->mu);
  impl_->require_open();
  const auto* target = impl_->lookup_record(id);
  if (!target) return {};
  const auto model_of = [](const ArtifactRecord& r) {
    auto m = r.provenance.find("model");
    return m == r.provenance.end() ? std::string() : m->second;
  };
  std::vector<std::string> out;
  for (const auto& kv : impl_->artifacts) {
    const auto& rec = kv.second;
    if (rec.ns != target->ns || rec.name == target->name) continue;
    if (rec.role != target->role || rec.type != target->type || model_of(rec) != model_of(*target)) continue;
    const auto* gen = rec.current();
    if (gen && gen->validation == ValidationState::VALID) out.push_back(kv.first);
  }
  return out;
}

// ---------------------------------------------------------------------------
// manifests
// ---------------------------------------------------------------------------
void ModelCache::manifest_add(const Manifest& m) {
  auto& im = *impl_;
  im.change([&] {
    const std::string ck = m.canonical_key();
    const auto old = im.manifests.find(ck);
    if (old == im.manifests.end() && im.manifests.size() >= im.config.limits.max_manifest_count)
      fail(ErrorCode::capacity_exceeded, "manifest count bound reached");
    Manifest mm = m;
    mm.validation = im.complete(mm) ? ValidationState::VALID : ValidationState::INVALID;
    if (mm.generation == 0) mm.generation = old == im.manifests.end() ? 1 : old->second.generation + 1;
    if (mm.created_at == 0) mm.created_at = platform::now_millis();
    im.storage.save_manifest(mm);  // durable first, then visible
    const char* state = to_string(mm.validation);
    im.manifests[ck] = std::move(mm);
    im.raise(EventType::MANIFEST_ADDED, {{"key", ck}, {"validation", state}});
  });
}

std::optional<Manifest> ModelCache::manifest_get(const ModelIdentity& model,
                                                 const ModelRevision& revision) const {
  std::shared_lock<std::shared_mutex> g(impl_->mu);
  impl_->require_open();
  auto it = impl_->manifests.find(Manifest::key_of(model, revision));
  if (it == impl_->manifests.end()) return std::nullopt;
  return it->second;
}

std::vector<std::string> ModelCache::manifest_list() const {
  std::shared_lock<std::shared_mutex> g(impl_->mu);
  impl_->require_open();
  std::vector<std::string> out;
  for (const auto& kv : impl_->manifests) out.push_back(kv.first);
  return out;
}

void ModelCache::manifest_invalidate(const ModelIdentity& model, const ModelRevision& revision) {
  auto& im = *impl_;
  im.change([&] {
    auto it = im.manifests.find(Manifest::key_of(model, revision));
    if (it == im.manifests.end()) fail(ErrorCode::not_found, "manifest not found");
    Manifest updated = it->second;
    updated.validation = ValidationState::INVALID;
    im.storage.save_manifest(updated);  // durable first, then visible
    it->second = std::move(updated);
    im.raise(EventType::MANIFEST_INVALIDATED, {{"key", it->first}});
  });
}

// ---------------------------------------------------------------------------
// lifetime / validation operations
// ---------------------------------------------------------------------------
void ModelCache::validate(const ArtifactId& id, bool force) {
  auto& im = *impl_;
  std::uint64_t number = 0;
  Digest digest;
  bool backed = false;
  {
    std::shared_lock<std::shared_mutex> g(im.mu);
    im.require_open();
    const auto& gen = Impl::require_generation(im.find_artifact(id)->second, id);
    if (!force && gen.validation == ValidationState::VALID) return;
    number = gen.generation;
    digest = gen.content_digest;
    backed = gen.backing_key.has_value();
  }
  // Hashing a large file blocks nobody.
  ObjectState state = backed ? im.storage.check_object(digest) : ObjectState::missing;
  im.change([&] {
    auto it = im.find_artifact(id);
    const auto* found = it->second.find_generation(number);
    if (!found || found->content_digest != digest) fail(ErrorCode::not_found, "generation not found");
    // Bad news is checked again: the bytes may have been written anew meanwhile. So
    // is good news about an object that has left the store since.
    if (backed && (state != ObjectState::intact || !im.storage.object_exists(digest)))
      state = im.storage.check_object(digest);
    if (state == ObjectState::unreadable) fail(ErrorCode::io_failure, "cannot read the content of " + it->first);
    if (state != ObjectState::intact) {
      const std::string key = it->first;
      count(im.stats.corruption_detections);
      count(im.stats.validation_failures);
      im.raise(EventType::CORRUPTION_DETECTED, {{"key", key}, {"reason", state == ObjectState::missing ? "missing" : "validation"}});
      im.raise(EventType::ARTIFACT_INVALID, {{"key", key}, {"gen", std::to_string(number)}});
      im.quarantine_backing(digest, "validation_failed");
      return;
    }
    im.backings[digest].present = true;
    im.recompute_accounting();
    // Intact bytes make a generation usable again, except one that was retired.
    if (found->validation != ValidationState::VALID && found->validation != ValidationState::RETIRED) {
      ArtifactRecord updated = it->second;
      updated.find_generation(number)->validation = ValidationState::VALID;
      im.store(it, std::move(updated));
    }
    im.raise(EventType::ARTIFACT_VALIDATED, {{"key", it->first}, {"gen", std::to_string(number)}});
  });
}

void ModelCache::quarantine(const ArtifactId& id, const std::string& reason) {
  auto& im = *impl_;
  im.change([&] {
    auto it = im.find_artifact(id);
    const auto& found = Impl::require_generation(it->second, id);
    const Digest digest = found.content_digest;
    const bool backed = found.backing_key.has_value();
    if (found.validation != ValidationState::QUARANTINED) {
      ArtifactRecord updated = it->second;
      updated.find_generation(found.generation)->validation = ValidationState::QUARANTINED;
      im.store(it, std::move(updated));
      im.raise(EventType::ARTIFACT_QUARANTINED, {{"key", it->first}, {"reason", reason}});
      im.tell_dependents(it->first, "quarantined");
    }
    // The bytes leave the object store, so nothing that shares them stays VALID.
    if (backed) im.quarantine_backing(digest, reason);
    else count(im.stats.quarantine_events);
  });
}

void ModelCache::purge(const ArtifactId& id) {
  auto& im = *impl_;
  im.change([&] {
    const auto it = im.find_artifact(id);
    const std::string lk = it->first;
    std::vector<std::uint64_t> named;   // the generations with the content asked for
    if (id.content_pin) {
      (void)Impl::require_generation(it->second, id);
      for (const auto& g : it->second.generations) if (g.content_digest == *id.content_pin) named.push_back(g.generation);
    }
    if (named.empty() || named.size() == it->second.generations.size()) {
      im.drop_record(lk);
    } else {
      for (const auto number : named) im.drop_generation(lk, number);
      im.check_manifests(lk);
      im.tell_dependents(lk, "removed");
    }
    im.raise(EventType::ARTIFACT_RETIRED, {{"key", lk}});
  });
}

void ModelCache::retire(const ArtifactId& id) {
  auto& im = *impl_;
  im.change([&] {
    auto it = im.find_artifact(id);
    ArtifactRecord updated = it->second;
    updated.find_generation(Impl::require_generation(it->second, id).generation)->validation = ValidationState::RETIRED;
    im.store(it, std::move(updated));
    im.raise(EventType::ARTIFACT_RETIRED, {{"key", it->first}});
    im.tell_dependents(it->first, "retired");
  });
}

void ModelCache::supersede(const ArtifactId& id, const std::string& suffix) {
  auto& im = *impl_;
  im.change([&] {
    auto it = im.find_artifact(id);
    GenerationRecord copy = Impl::require_generation(it->second, id);
    const Digest digest = copy.content_digest;
    const auto b = im.backings.find(digest);
    const bool present = b != im.backings.end() && b->second.present;
    const std::uint64_t now = im.next_update();
    copy.current = true;
    copy.created_at = now;

    ArtifactRecord updated = it->second;
    for (auto& g : updated.generations) g.current = false;
    if (suffix.empty()) {
      copy.generation = ++updated.current_generation;
      updated.generations.push_back(copy);
      updated.updated_at = now;
      im.store(it, std::move(updated));
      if (copy.backing_key) im.add_reference(digest, copy.size, present);
      im.raise(EventType::ARTIFACT_SUPERSEDED, {{"key", it->first}, {"gen", std::to_string(copy.generation)}});
    } else {
      // The new name is an artifact name like any other: one that could not be read
      // back from disk is refused here, not when the cache is next opened.
      if (suffix.find('/') != std::string::npos || suffix.find('\\') != std::string::npos)
        fail(ErrorCode::invalid_argument, "supersede suffix must not contain path separators");
      detail::check_artifact_name("supersede target name", id.name + suffix);
      const std::string lk2 = logical_key(id.ns.str(), id.name + suffix);
      if (im.artifacts.count(lk2)) fail(ErrorCode::already_exists, "supersede target already exists");
      if (im.logical_count >= im.config.limits.max_object_count)
        fail(ErrorCode::capacity_exceeded, "artifact count bound reached");
      const auto deps = graph_keys(it->second.dependencies);
      for (const auto& d : deps)
        if (d == lk2 || im.graph.ancestors(d).count(lk2)) fail(ErrorCode::dependency_cycle, "the new name closes a dependency cycle");
      if (im.graph.edge_count() + deps.size() > im.config.limits.max_dependency_edges)
        fail(ErrorCode::capacity_exceeded, "dependency edge bound reached");
      ArtifactRecord next = it->second;
      next.name = id.name + suffix;
      next.created_at = next.updated_at = now;
      next.current_generation = copy.generation = 1;
      next.generations = {copy};
      im.storage.save_record(next);
      try {
        im.store(it, std::move(updated));
      } catch (...) {
        // Both or none: the new record goes away with the change that failed.
        try { im.storage.remove_record(next.ns, next.name); } catch (...) {}
        throw;
      }
      im.artifacts[lk2] = std::move(next);
      if (copy.backing_key) im.add_reference(digest, copy.size, present);
      im.graph.set_dependencies(lk2, deps);
      im.raise(EventType::ARTIFACT_SUPERSEDED, {{"key", logical_key(id.ns.str(), id.name)}, {"new", lk2}});
    }
    im.recompute_accounting();
  });
}

std::uint64_t ModelCache::generations(const ArtifactId& id) const {
  std::shared_lock<std::shared_mutex> g(impl_->mu);
  impl_->require_open();
  auto it = impl_->artifacts.find(node_key(id));
  return it == impl_->artifacts.end() ? 0 : it->second.generations.size();
}

// ---------------------------------------------------------------------------
// aliases
// ---------------------------------------------------------------------------
void ModelCache::alias_set(const std::string& alias, const ArtifactId& target) {
  auto& im = *impl_;
  if (alias.empty()) fail(ErrorCode::invalid_argument, "alias must be non-empty");
  if (alias.find('\n') != std::string::npos || alias.find('\0') != std::string::npos ||
      !canon::detail::valid_utf8(alias))
    fail(ErrorCode::invalid_argument, "alias contains forbidden character");
  im.change([&] {
    const auto tgt = target.canonical();
    if (im.aliases.count(alias) == 0 && im.aliases.size() >= im.config.limits.max_alias_count)
      fail(ErrorCode::capacity_exceeded, "alias count bound reached");
    im.storage.save_alias(alias, tgt);  // durable first, then visible
    im.aliases[alias] = tgt;
    im.raise(EventType::ALIAS_UPDATED, {{"alias", alias}, {"target", tgt}});
  });
}

bool ModelCache::alias_remove(const std::string& alias) {
  auto& im = *impl_;
  bool removed = false;
  im.change([&] {
    auto it = im.aliases.find(alias);
    if (it == im.aliases.end()) return;
    im.storage.remove_alias(alias);
    im.aliases.erase(it);
    im.raise(EventType::ALIAS_UPDATED, {{"alias", alias}, {"target", ""}});
    removed = true;
  });
  return removed;
}

std::optional<std::string> ModelCache::alias_get(const std::string& alias) const {
  std::shared_lock<std::shared_mutex> g(impl_->mu);
  impl_->require_open();
  auto it = impl_->aliases.find(alias);
  if (it == impl_->aliases.end()) return std::nullopt;
  return it->second;
}

std::vector<std::string> ModelCache::alias_list() const {
  std::shared_lock<std::shared_mutex> g(impl_->mu);
  impl_->require_open();
  std::vector<std::string> out;
  for (const auto& kv : impl_->aliases) out.push_back(kv.first);
  return out;
}

// ---------------------------------------------------------------------------
// pinning
// ---------------------------------------------------------------------------
void ModelCache::pin(const ArtifactId& id) {
  auto& im = *impl_;
  im.change([&] {
    auto it = im.find_artifact(id);
    if (it->second.pinned) return;
    ArtifactRecord updated = it->second;
    updated.pinned = true;
    im.store(it, std::move(updated));
  });
}

void ModelCache::unpin(const ArtifactId& id) {
  auto& im = *impl_;
  im.change([&] {
    auto it = im.find_artifact(id);
    if (!it->second.pinned) return;
    ArtifactRecord updated = it->second;
    updated.pinned = false;
    im.store(it, std::move(updated));
  });
}

bool ModelCache::is_pinned(const ArtifactId& id) const {
  std::shared_lock<std::shared_mutex> g(impl_->mu);
  impl_->require_open();
  auto it = impl_->artifacts.find(node_key(id));
  return it != impl_->artifacts.end() && it->second.pinned;
}

// ---------------------------------------------------------------------------
// dependency graph queries
// ---------------------------------------------------------------------------
std::vector<std::string> ModelCache::dependencies(const ArtifactId& id) const {
  std::shared_lock<std::shared_mutex> g(impl_->mu);
  impl_->require_open();
  return impl_->graph.dependencies(node_key(id));
}

std::vector<std::string> ModelCache::dependents(const ArtifactId& id) const {
  std::shared_lock<std::shared_mutex> g(impl_->mu);
  impl_->require_open();
  return impl_->graph.dependents(node_key(id));
}

std::vector<std::string> ModelCache::ancestors(const ArtifactId& id) const {
  std::shared_lock<std::shared_mutex> g(impl_->mu);
  impl_->require_open();
  const auto found = impl_->graph.ancestors(node_key(id));
  return {found.begin(), found.end()};
}

// ---------------------------------------------------------------------------
// explainability
// ---------------------------------------------------------------------------
ExplainResult ModelCache::Impl::explain(const LookupRequest& req, const std::optional<std::string>& only) const {
  ExplainResult r;
  r.requested_identity = req.id ? req.id->canonical() : only ? *only : std::string("*");
  r.compatibility_key = req.compatibility.canonical();
  r.cache_budget_bytes = config.limits.max_total_bytes;

  // Everything below reads shared state, so the lock comes first.
  std::shared_lock<std::shared_mutex> g(mu);
  require_open();
  r.physical_bytes = physical_bytes;

  // The same checks and the same preference a lookup applies.
  std::vector<Hit> accepted;
  std::optional<ReuseAction> refused;   // for the state of the one artifact asked for
  auto look = [&](const std::string& key, const ArtifactRecord& rec, const GenerationRecord* gen) {
    if (!gen) return;
    r.candidates_evaluated.push_back(key);
    if (const char* why = mismatch(rec, req, config.enforce_compatibility)) {
      r.candidates_rejected.push_back({key, why});
    } else if (req.require_valid && gen->validation != ValidationState::VALID) {
      r.candidates_rejected.push_back({key, std::string("validation ") + to_string(gen->validation)});
      if (req.id || only) refused = action_for(gen->validation, true);
    } else {
      accepted.push_back({&rec, gen});
    }
  };
  if (req.id) {
    if (const auto* rec = lookup_record(*req.id)) look(rec->logical_key(), *rec, chosen(*rec, *req.id));
  } else {
    for (const auto& kv : artifacts) if (!only || kv.first == *only) look(kv.first, kv.second, kv.second.current());
  }
  std::sort(accepted.begin(), accepted.end(), preferred);
  if (!accepted.empty()) {
    const auto& [rec, gen] = accepted.front();
    r.selected_artifact = rec->logical_key();
    r.validation = gen->validation;
    r.generation = gen->generation;
    r.expected_reuse_bytes = gen->size;
    r.dependencies = rec->dependencies;
    auto b = backings.find(gen->content_digest);
    r.dedup = gen->backing_key && b != backings.end() && b->second.refcount > 1;
    r.selected_action = action_for(gen->validation, req.require_valid);
  } else {
    if (req.id) r.dependencies = graph.dependencies(node_key(*req.id));
    if (!r.candidates_rejected.empty()) r.rejected_reason = r.candidates_rejected.front().second;
    r.selected_action = refused ? *refused
                       : r.candidates_rejected.empty() ? ReuseAction::FETCH_REQUIRED : ReuseAction::REJECT_INCOMPATIBLE;
  }
  return r;
}

ExplainResult ModelCache::explain(const LookupRequest& req) const { return impl_->explain(req, std::nullopt); }

ExplainResult ModelCache::explain_reuse(const ReuseRequest& req) const {
  LookupRequest lr;
  lr.type = req.type; lr.role = req.role; lr.version = req.version;
  lr.format = req.format; lr.architecture = req.architecture;
  lr.compatibility = req.compatibility; lr.model = req.model; lr.revision = req.revision;
  lr.require_valid = req.allow_valid_only;
  return impl_->explain(lr, req.logical_key);
}

// ---------------------------------------------------------------------------
// observability
// ---------------------------------------------------------------------------
Stats& ModelCache::stats() noexcept { return impl_->stats; }
EventBus& ModelCache::events() noexcept { return impl_->events; }

Snapshot ModelCache::snapshot() const {
  auto& im = *impl_;
  std::shared_lock<std::shared_mutex> g(im.mu);
  Snapshot s;
  s.cache_generation = im.cache_generation;
  s.logical_artifact_count = im.artifacts.size();
  s.total_logical_bytes = im.logical_bytes;
  s.total_physical_bytes = im.physical_bytes;
  for (const auto& b : im.backings) {
    if (!b.second.present) continue;
    ++s.physical_backing_count;
    s.dedup_bytes_saved += (b.second.refcount - 1) * b.second.bytes;
  }
  for (const auto& kv : im.artifacts) {
    if (kv.second.pinned) ++s.pinned_count;
    const auto* gen = kv.second.current();
    if (!gen) continue;
    if (gen->validation == ValidationState::VALID) ++s.valid_count;
    else if (gen->validation == ValidationState::INVALID) ++s.invalid_count;
    else if (gen->validation == ValidationState::QUARANTINED) ++s.quarantined_count;
  }
  s.manifest_count = im.manifests.size();
  s.alias_count = im.aliases.size();
  s.dependency_edge_count = im.graph.edge_count();
  s.capacity_bytes = im.config.limits.max_total_bytes;
  s.lookups = im.stats.lookups.load(std::memory_order_relaxed);
  s.hits = im.stats.hits.load(std::memory_order_relaxed);
  s.misses = im.stats.misses.load(std::memory_order_relaxed);
  s.evicted = im.stats.artifacts_evicted.load(std::memory_order_relaxed);
  return s;
}

// ---------------------------------------------------------------------------
// maintenance
// ---------------------------------------------------------------------------
std::size_t ModelCache::gc() {
  auto& im = *impl_;
  std::size_t removed = 0;
  im.change([&] {
    std::lock_guard<std::mutex> cg(im.cas_mu);
    std::vector<Digest> objects;
    im.storage.list_object_digests(objects);
    for (const auto& d : objects)
      if (im.backings.count(d) == 0 && im.storage.remove_object(d)) ++removed;
  });
  return removed;
}

std::vector<EvictionRecord> ModelCache::evict(std::optional<std::uint64_t> max_bytes) {
  auto& im = *impl_;
  std::vector<EvictionRecord> out;
  im.change([&] {
    std::vector<std::string> plan;
    {
      Impl::Planner planner(im, "", {});
      std::uint64_t gone = 0;
      std::size_t seen = 0;
      planner.give_up_artifacts([&] {
        for (; seen < planner.victims.size(); ++seen)
          if (const auto* gen = im.artifacts.at(planner.victims[seen]).current()) gone += gen->size;
        return max_bytes && gone >= *max_bytes;
      });
      plan = std::move(planner.victims);
    }
    for (const auto& key : plan) {
      EvictionRecord er;
      er.artifact_key = key;
      const auto* gen = im.artifacts.at(key).current();
      if (gen) { er.digest = gen->content_digest; er.bytes = gen->size; er.generation = gen->generation; }
      const bool backed = gen && gen->backing_key;
      im.evict_one(key);
      er.freed_backing = backed && im.backings.count(er.digest) == 0;
      er.policy_reason = "least recently updated";
      out.push_back(er);
    }
  });
  return out;
}

std::size_t ModelCache::verify() const {
  auto& im = *impl_;
  std::set<Digest> look;
  {
    std::shared_lock<std::shared_mutex> g(im.mu);
    im.require_open();
    std::vector<Digest> objects;
    im.storage.list_object_digests(objects);
    look.insert(objects.begin(), objects.end());
    for (const auto& b : im.backings) if (b.second.present) look.insert(b.first);
  }
  // Hashing the whole store blocks nobody.
  std::size_t bad = 0;
  for (const auto& d : look) {
    const ObjectState first = im.storage.check_object(d);
    if (first == ObjectState::intact) continue;
    std::shared_lock<std::shared_mutex> g(im.mu);
    im.require_open();
    const ObjectState now = im.storage.check_object(d);
    if (now == ObjectState::unreadable) fail(ErrorCode::io_failure, "cannot read the object " + d.hex());
    auto b = im.backings.find(d);
    if (now == ObjectState::corrupt || (now == ObjectState::missing && b != im.backings.end() && b->second.present)) ++bad;
  }
  return bad;
}

void ModelCache::save() {
  auto& im = *impl_;
  im.change([&] {
    for (const auto& kv : im.artifacts) im.storage.save_record(kv.second);
    for (const auto& kv : im.manifests) im.storage.save_manifest(kv.second);
    for (const auto& kv : im.aliases) im.storage.save_alias(kv.first, kv.second);
    ++im.cache_generation;
  });
}

void ModelCache::restore() {
  auto& im = *impl_;
  im.change([&] {
    State fresh = im.build(im.storage.scan());
    static_cast<State&>(im) = std::move(fresh);
    ++im.cache_generation;
    count(im.stats.restores);
  });
}

}  // namespace model_cache
