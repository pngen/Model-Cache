#include "model_cache/events.hpp"

#include "model_cache/detail/platform.hpp"
#include "model_cache/error.hpp"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace model_cache {

struct EventBus::Core {
  mutable std::mutex mu;
  std::condition_variable idle;   // a callback returned
  std::vector<std::shared_ptr<Subscription::Entry>> subs;
  std::uint32_t next_id = 1;
  std::uint32_t max_subs = 0;
  std::uint32_t max_backlog = 0;
  std::deque<Event> backlog;
  std::uint64_t sequence = 0;
};

struct Subscription::Entry {
  std::uint32_t id = 0;
  EventCallback cb;
  std::weak_ptr<EventBus::Core> bus;
  // Guarded by the bus mutex.
  bool active = true;
  std::vector<std::thread::id> running;   // threads inside the callback
};

Subscription::~Subscription() { unsubscribe(); }

Subscription::Subscription(Subscription&& o) noexcept : id_(o.id_), entry_(std::move(o.entry_)) { o.id_ = 0; }

Subscription& Subscription::operator=(Subscription&& o) noexcept {
  if (this != &o) {
    unsubscribe();
    id_ = o.id_;
    entry_ = std::move(o.entry_);
    o.id_ = 0;
  }
  return *this;
}

void Subscription::unsubscribe() {
  const auto entry = std::move(entry_);
  entry_.reset();
  if (!entry) return;
  const auto core = entry->bus.lock();
  if (!core) return;   // the bus is gone, and its callbacks with it
  std::unique_lock<std::mutex> g(core->mu);
  entry->active = false;
  // The entry is removed, not just switched off: the bound counts live subscriptions.
  core->subs.erase(std::remove(core->subs.begin(), core->subs.end(), entry), core->subs.end());
  const auto self = std::this_thread::get_id();
  core->idle.wait(g, [&] {
    return std::all_of(entry->running.begin(), entry->running.end(), [&](std::thread::id t) { return t == self; });
  });
}

EventBus::EventBus(std::uint32_t max_subs, std::uint32_t max_backlog) : core_(std::make_shared<Core>()) {
  core_->max_subs = max_subs;
  core_->max_backlog = max_backlog;
}

EventBus::~EventBus() = default;

Subscription EventBus::subscribe(EventCallback cb) {
  if (!cb) fail(ErrorCode::invalid_argument, "event callback must not be empty");
  auto entry = std::make_shared<Subscription::Entry>();
  entry->cb = std::move(cb);
  entry->bus = core_;
  std::lock_guard<std::mutex> g(core_->mu);
  if (core_->subs.size() >= core_->max_subs)
    fail(ErrorCode::capacity_exceeded, "event subscription bound reached");
  entry->id = core_->next_id++;
  core_->subs.push_back(entry);
  Subscription s;
  s.id_ = entry->id;
  s.entry_ = std::move(entry);
  return s;
}

void EventBus::unsubscribe(std::uint32_t id) {
  Subscription handle;   // does the work, and the waiting, when it goes out of scope
  std::lock_guard<std::mutex> g(core_->mu);
  for (const auto& s : core_->subs)
    if (s->id == id) { handle.id_ = id; handle.entry_ = s; break; }
}

void EventBus::emit(EventType type, std::map<std::string, std::string> fields) {
  Event ev;
  ev.type = type;
  ev.timestamp = platform::now_millis();
  ev.fields = std::move(fields);

  const auto core = core_;
  const auto self = std::this_thread::get_id();
  std::vector<std::shared_ptr<Subscription::Entry>> targets;
  {
    std::lock_guard<std::mutex> g(core->mu);
    // Sequence numbers are handed out under the lock, so they are unique and the
    // backlog is in sequence order.
    ev.sequence = ++core->sequence;
    targets = core->subs;
    core->backlog.push_back(ev);
    while (core->backlog.size() > core->max_backlog) core->backlog.pop_front();
  }
  // Invoke callbacks with NO lock held.
  for (const auto& t : targets) {
    {
      std::lock_guard<std::mutex> g(core->mu);
      if (!t->active) continue;
      t->running.push_back(self);
    }
    try { t->cb(ev); } catch (...) { /* subscriber errors never break the runtime */ }
    {
      std::lock_guard<std::mutex> g(core->mu);
      t->running.erase(std::find(t->running.begin(), t->running.end(), self));
    }
    core->idle.notify_all();
  }
}

std::uint64_t EventBus::sequence() const noexcept {
  std::lock_guard<std::mutex> g(core_->mu);
  return core_->sequence;
}

std::size_t EventBus::subscriber_count() const {
  std::lock_guard<std::mutex> g(core_->mu);
  return core_->subs.size();
}

std::vector<Event> EventBus::recent(std::size_t max) {
  std::lock_guard<std::mutex> g(core_->mu);
  const std::size_t n = std::min(max, core_->backlog.size());
  return std::vector<Event>(core_->backlog.end() - static_cast<std::ptrdiff_t>(n), core_->backlog.end());
}

}  // namespace model_cache
