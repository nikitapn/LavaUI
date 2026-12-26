#pragma once
// Paper maps: what people drew on them, and where that is in the world
// (docs/forge-navigation.md). Nothing on one says where anybody is.
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "forge/math.hpp"

namespace forge {

/// A place on a sheet: m to the east and north of its middle.
struct MapPoint {
  float x = 0, y = 0;
  friend bool operator==(const MapPoint&, const MapPoint&) = default;
};
struct MapPin {
  enum class Is : uint8_t { Base, Vor, Core, Oil, Ore, Mark };
  static constexpr size_t kKinds = 6, kLongest = 24;
  uint32_t id = 0;
  MapPoint at{};
  Is is = Is::Mark;
  std::string label{};
  friend bool operator==(const MapPin&, const MapPin&) = default;
};
/// From a place along a bearing: 0 for north there, and 90 for east.
struct MapRay {
  uint32_t id = 0;
  MapPoint at{};
  float bearing = 0;
  float length = 5000;  ///< m
  friend bool operator==(const MapRay&, const MapRay&) = default;
};
/// In pencil. Its points are whole metres.
struct MapStroke {
  static constexpr size_t kMost = 64, kColors = 4;
  uint32_t id = 0;
  uint8_t color = 0;
  std::vector<std::array<int16_t, 2>> points{};
  friend bool operator==(const MapStroke&, const MapStroke&) = default;
};
struct MapErase {
  uint32_t id = 0;
  friend bool operator==(const MapErase&, const MapErase&) = default;
};
/// One thing somebody did to a sheet. What is new gets its number there.
using MapEdit = std::variant<MapPin, MapRay, MapStroke, MapErase>;

struct MapSheet {
  static constexpr size_t kPins = 256, kRays = 128, kStrokes = 256;
  uint32_t id = 0, next = 1;
  DVec3 origin{};    ///< of its middle, on the ground
  float span = 6000;  ///< how wide it is, m
  std::vector<MapPin> pins{};
  std::vector<MapRay> rays{};
  std::vector<MapStroke> strokes{};
  /// False when that makes no sense, or there is no room for it. The number of
  /// what is new is `next`, if it has none, so that all who hear of it agree.
  bool apply(MapEdit& edit);
  bool sound() const;
  friend bool operator==(const MapSheet&, const MapSheet&) = default;
};
bool sound(const MapEdit& edit, float span);

/// Where a place of the world is on a sheet, and the other way round, as high as
/// the sheet's middle. A planet of `radius` m is seen from its own middle: then
/// the shortest way between two places is a straight line on paper, and so is
/// every bearing. None for what is on the other side of it.
std::optional<MapPoint> onSheet(const MapSheet& sheet, DVec3 place, double radius);
DVec3 offSheet(const MapSheet& sheet, MapPoint at, double radius);
/// Where a ray ends on paper, and how far two places are from each other, m.
MapPoint endOf(const MapSheet& sheet, const MapRay& ray, double radius);
double metresBetween(const MapSheet& sheet, MapPoint a, MapPoint b, double radius);

/// Which of them somebody there uses: one they are well inside of. Null for none.
const MapSheet* sheetOver(const std::vector<MapSheet>& all, DVec3 place, double radius);

/// The face of a survey board, in points of its picture: the sheet at the left,
/// and what one draws with beside it.
struct MapFace {
  static constexpr float kWidth = 1024, kHeight = 768, kSheet = 768;
};

/// What somebody has in hand at a board. It is theirs alone.
class MapHand {
 public:
  enum class Tool : uint8_t { Pin, Bearing, Pencil, Ruler, Erase, Zoom };
  Tool tool = Tool::Pin;
  MapPin::Is kind = MapPin::Is::Mark;
  uint8_t color = 0;
  std::string label{}, degrees{};
  /// What is seen of the sheet: its middle, and how many times larger.
  MapPoint middle{};
  float zoom = 1;
  /// The pin a ray is to begin at.
  std::optional<uint32_t> from{};
  std::optional<MapPoint> a{}, b{};
  std::vector<MapPoint> line{};
  bool drawing = false;
  friend bool operator==(const MapHand&, const MapHand&) = default;

  struct Button {
    float x, y, w, h;
    std::string title;
    int does = 0;
    bool lit = false;
  };
  std::vector<Button> buttons() const;

  /// Between points of the picture and the sheet.
  MapPoint under(const MapSheet& sheet, float x, float y) const;
  MapPoint seen(const MapSheet& sheet, MapPoint at) const;

  /// The pointer goes down, moves, and comes up: what is done to the sheet, if
  /// anything is.
  std::optional<MapEdit> press(const MapSheet& sheet, double radius, float x, float y);
  void drag(const MapSheet& sheet, float x, float y);
  /// So many times, with what is under that point staying there.
  void closer(const MapSheet& sheet, float times, float x, float y);
  std::optional<MapEdit> release();
  /// A key of a keyboard does what that button does, where there is one.
  std::optional<MapEdit> type(const MapSheet& sheet, char key);

 private:
  std::optional<MapEdit> does(const MapSheet& sheet, int what);
};

}  // namespace forge
