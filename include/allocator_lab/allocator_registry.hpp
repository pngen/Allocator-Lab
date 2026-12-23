#pragma once

// Allocator Lab 1.0.0
// Allocator registry: stable-id registration and lookup.
//
// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs

#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <utility>
#include <vector>

#include "allocator_lab/allocator.hpp"
#include "allocator_lab/identity.hpp"
#include "allocator_lab/error.hpp"

namespace allocator_lab {

/// Thread-safe registry mapping a stable AllocatorId to a strategy instance.
///
/// Reads (lookup/iterate) take a shared lock; registration/take takes a unique
/// lock. No user callbacks are invoked and no strategy is destroyed while a lock is
/// held. Ids are listed in ascending order.
class AllocatorRegistry {
public:
    AllocatorRegistry() = default;
    AllocatorRegistry(const AllocatorRegistry&) = delete;
    AllocatorRegistry& operator=(const AllocatorRegistry&) = delete;

    /// Register a strategy under its own id, or a fresh one when it has none. Returns
    /// the id, or 0 when there is no strategy or its id is taken.
    AllocatorId register_allocator(std::unique_ptr<AllocatorStrategy> strategy) {
        if (!strategy) return 0;
        std::unique_lock lock(mutex_);
        AllocatorId id = strategy->id();
        if (id == 0) {
            // Never hand out an id that a self-identified strategy already holds.
            do { id = ids_.next(); } while (id_to_strategy_.count(id) != 0);
            strategy->set_id(id);
        } else if (id_to_strategy_.count(id) != 0) {
            // The id belongs to another strategy: this one is not registered, and
            // the caller is not given an id that would resolve to the other one.
            return 0;
        }
        id_to_strategy_.emplace(id, std::move(strategy));
        return id;
    }

    /// Register a strategy under an explicit caller-provided id. Fails if the id
    /// is 0 or already in use.
    Error register_allocator_at(std::unique_ptr<AllocatorStrategy> strategy, AllocatorId requested_id) {
        if (requested_id == 0)
            return make_error(ErrorCode::invalid_argument, "allocator id 0 is reserved");
        if (!strategy) return make_error(ErrorCode::invalid_argument, "no strategy given");
        std::unique_lock lock(mutex_);
        if (id_to_strategy_.count(requested_id) != 0)
            return make_error(ErrorCode::already_live, "allocator id already registered");
        strategy->set_id(requested_id);
        id_to_strategy_.emplace(requested_id, std::move(strategy));
        return Error{};
    }

    /// Look up a strategy by id. Returns nullptr if not registered. The pointer is valid
    /// until the strategy is unregistered; share() keeps the strategy alive.
    AllocatorStrategy* find(AllocatorId id) const { return share(id).get(); }

    std::shared_ptr<AllocatorStrategy> share(AllocatorId id) const {
        std::shared_lock lock(mutex_);
        auto it = id_to_strategy_.find(id);
        return it == id_to_strategy_.end() ? nullptr : it->second;
    }

    /// Remove a strategy; it is destroyed once nobody shares it. Returns false if not
    /// present.
    bool unregister(AllocatorId id) {
        std::shared_ptr<AllocatorStrategy> gone;
        std::unique_lock lock(mutex_);
        auto it = id_to_strategy_.find(id);
        if (it == id_to_strategy_.end()) return false;
        gone = std::move(it->second);
        id_to_strategy_.erase(it);
        lock.unlock();
        return true;
    }

    bool contains(AllocatorId id) const {
        std::shared_lock lock(mutex_);
        return id_to_strategy_.count(id) != 0;
    }

    std::size_t size() const {
        std::shared_lock lock(mutex_);
        return id_to_strategy_.size();
    }

    std::vector<AllocatorId> ids() const {
        std::shared_lock lock(mutex_);
        std::vector<AllocatorId> out;
        out.reserve(id_to_strategy_.size());
        for (const auto& kv : id_to_strategy_) out.push_back(kv.first);
        return out;
    }

    /// Iterate all strategies. The callback is invoked WITHOUT the lock held; a strategy
    /// that is unregistered meanwhile lives until the iteration ends.
    template <typename F>
    void for_each(F&& f) const {
        std::vector<std::shared_ptr<AllocatorStrategy>> snapshot;
        {
            std::shared_lock lock(mutex_);
            snapshot.reserve(id_to_strategy_.size());
            for (const auto& kv : id_to_strategy_) snapshot.push_back(kv.second);
        }
        for (const auto& s : snapshot) f(*s);
    }

    /// Remove every strategy.
    void clear() {
        decltype(id_to_strategy_) gone;
        std::unique_lock lock(mutex_);
        gone.swap(id_to_strategy_);
        lock.unlock();
    }

private:
    mutable std::shared_mutex mutex_;
    std::map<AllocatorId, std::shared_ptr<AllocatorStrategy>> id_to_strategy_;
    IdGenerator ids_;
};

} // namespace allocator_lab
