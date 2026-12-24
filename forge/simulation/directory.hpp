#pragma once
// Which entity of the registry an id stands for. The registry's own handles
// stay in the simulation, so what is saved or sent does not hang on them.
#include <entt/entity/entity.hpp>
#include <vector>

#include "forge/model.hpp"

namespace forge {

class Directory {
 public:
  EntityId add(entt::entity entity) {
    uint32_t index;
    if (free_.empty()) {
      index = uint32_t(slots_.size());
      slots_.push_back({});
    } else {
      index = free_.back();
      free_.pop_back();
    }
    slots_[index].entity = entity;
    return {index, slots_[index].generation};
  }

  /// `entt::null` for one that is gone or never was.
  entt::entity find(EntityId id) const {
    return id && id.index < slots_.size() && slots_[id.index].generation == id.generation ? slots_[id.index].entity
                                                                                         : entt::entity{entt::null};
  }

  void remove(EntityId id) {
    if (find(id) == entt::null) return;
    Slot& slot = slots_[id.index];
    slot.entity = entt::null;
    // One that ran through all generations is not given out again.
    if (++slot.generation != 0) free_.push_back(id.index);
  }

  /// All it takes to give out the same ids again.
  struct Saved {
    std::vector<uint32_t> generations;
    std::vector<uint32_t> free;
  };
  Saved save() const {
    Saved out{{}, free_};
    for (const Slot& slot : slots_) out.generations.push_back(slot.generation);
    return out;
  }
  void restore(const Saved& saved) {
    slots_.clear();
    for (const uint32_t generation : saved.generations) slots_.push_back({entt::null, generation});
    free_ = saved.free;
  }
  /// Once all have been put: each slot is somebody's, or free, or worn out,
  /// and only one of them. Else an id could mean two things, or none.
  bool whole() const {
    std::vector<bool> free(slots_.size());
    for (const uint32_t index : free_) {
      if (index >= slots_.size() || free[index]) return false;
      free[index] = true;
    }
    for (size_t i = 0; i < slots_.size(); ++i) {
      const bool taken = slots_[i].entity != entt::null, worn = slots_[i].generation == 0;
      if (int(taken) + int(free[i]) + int(worn) != 1) return false;
    }
    return true;
  }
  /// Gives an entity the id it had. False when that is not to be had.
  bool put(EntityId id, entt::entity entity) {
    if (!id || id.index >= slots_.size() || slots_[id.index].generation != id.generation || slots_[id.index].entity != entt::null)
      return false;
    slots_[id.index].entity = entity;
    return true;
  }

 private:
  struct Slot {
    entt::entity entity = entt::null;
    uint32_t generation = 1;
  };
  std::vector<Slot> slots_;
  std::vector<uint32_t> free_;
};

}  // namespace forge
