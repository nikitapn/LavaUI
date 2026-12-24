#pragma once
// How high the lakes stand, packed for others: a level for each cell of the
// planet's map, or how that differs from before. A lake has one level
// throughout, and lies in rows of cells, so that is what is written down.
#include <cstdint>
#include <span>
#include <vector>

namespace forge {

/// `then` of the same size, or nothing for all of them. Empty when there is no
/// difference.
std::vector<uint8_t> packLevels(std::span<const float> now, std::span<const float> then);
/// Changes `levels`, or with `whole` says them all. False, and they are not
/// to be used, when it does not make sense.
bool unpackLevels(std::span<const uint8_t> bytes, std::span<float> levels, bool whole);

}  // namespace forge
