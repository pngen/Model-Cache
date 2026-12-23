#pragma once
// Model Cache — bounded structured event bus.
//
// Subscriptions are bounded. Callbacks are ALWAYS invoked outside any internal
// lock: emit() copies active subscribers to a local vector under a brief lock,
// releases it, then invokes callbacks with no cache lock held, so a subscriber
// can safely call back into the cache without deadlock/reentrancy.

#include "model_cache/types.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace model_cache {

struct Event {
  EventType type;
  std::uint64_t sequence = 0;      // monotonic
  std::uint64_t timestamp = 0;     // epoch millis
  std::map<std::string, std::string> fields;  // small, bounded key/value
};

using EventCallback = std::function<void(const Event&)>;

/// A subscription handle; destroying it unsubscribes. It may outlive the bus.
class Subscription {
 public:
  Subscription() = default;
  ~Subscription();
  Subscription(const Subscription&) = delete;
  Subscription& operator=(const Subscription&) = delete;
  Subscription(Subscription&& o) noexcept;
  Subscription& operator=(Subscription&& o) noexcept;

  /// No call to the callback starts after this returns, and none is running on
  /// another thread. From inside the callback it returns at once.
  void unsubscribe();
  std::uint32_t id() const noexcept { return id_; }

 private:
  friend class EventBus;
  struct Entry;
  std::uint32_t id_ = 0;
  std::shared_ptr<Entry> entry_;
};

class EventBus {
 public:
  EventBus(std::uint32_t max_subscriptions, std::uint32_t max_backlog);
  ~EventBus();
  EventBus(const EventBus&) = delete;
  EventBus& operator=(const EventBus&) = delete;

  Subscription subscribe(EventCallback cb);
  void unsubscribe(std::uint32_t id);

  /// Emit an event to all current subscribers. Never invoked with cache locks.
  void emit(EventType type, std::map<std::string, std::string> fields = {});

  std::uint64_t sequence() const noexcept;
  std::size_t subscriber_count() const;
  std::vector<Event> recent(std::size_t max);

 private:
  struct Core;
  std::shared_ptr<Core> core_;
  friend class Subscription;
};

}  // namespace model_cache
