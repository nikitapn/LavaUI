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

 private:
  struct Slot {
    entt::entity entity = entt::null;
    uint32_t generation = 1;
  };
  std::vector<Slot> slots_;
  std::vector<uint32_t> free_;
};

}  // namespace forge
