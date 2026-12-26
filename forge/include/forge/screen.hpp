#pragma once
// What a touchscreen shows and does: words, readings and buttons on 512 x 384
// points, from the top left. The world works out the readings and does what a
// button says; who looks at one only draws it.
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "forge/geology.hpp"
#include "forge/parts.hpp"

namespace forge {

struct ScreenLayout {
  static constexpr float kWidth = 512, kHeight = 384;
  static constexpr size_t kMost = 64, kLongest = 128;

  struct Widget {
    /// Cores are strips of rock side by side, by how high it lies.
    enum class Is : uint8_t { Label, Readout, Gauge, Button, Core };
    /// Of the world: what is made and used, kW. Of `part`: how far the water
    /// falls, m, what goes through, m3/s, and how far it is open, in hundredths.
    /// Of a well its pressure, bar, what comes up, l/s, and its mud, kg/l.
    /// Or what a machine makes or draws, kW.
    /// Or how full it is, or the share of water in what it gives, %.
    /// The layers under a thumper's line, in a Core.
    /// From which side of the radio mast `part` the mast `works` is, in degrees,
    /// and how well that hears it, %.
    /// Or what is sent on `path`, as a program names it.
    enum class Reads : uint8_t { Nothing, Made, Used, Head, Flow, Open, Signal, Hertz, Core, Pressure, Litres, Mud, Power, Share, Line, Bearing, Radio };
    /// Opens `part` by `value`, or by so much more, turns it on or off, sends
    /// on a channel, takes the letter `channel` of a call sign `value` further, or
    /// has the screen itself changed, which is for the app.
    enum class Does : uint8_t { Nothing, Open, Step, Toggle, SendBool, SendReal, Edit, Pump, Letter };

    std::string id{};
    Is is = Is::Label;
    float x = 0, y = 0, w = 0, h = 0;
    std::string title{};
    Reads reads = Reads::Nothing;
    PartRef shows{};
    std::string path{};
    Does does = Does::Nothing;
    PartRef works{};
    int32_t channel = 0;
    float value = 0;
    float lo = 0, hi = 100;
    std::string unit{};
    /// Red in its low byte.
    std::optional<uint32_t> color{};

    bool under(float px, float py) const { return px >= x && px <= x + w && py >= y && py <= y + h; }
    friend bool operator==(const Widget&, const Widget&) = default;
  };

  std::string title = "PLANT CONTROL HMI";
  std::vector<Widget> widgets{};

  /// The button there: the last one that was put there, but EDIT before any.
  const Widget* button(float px, float py) const;
  /// Nothing in it is too long, nor no number.
  bool sound() const;
  /// With a way to change it again: without one it would stay as it is.
  ScreenLayout editable() &&;
  /// What one shows that nobody changed yet, for the first of the gates and
  /// turbines there are.
  static ScreenLayout ready(PartRef gate, PartRef turbine);
  /// Of one that is tied to a drill: what those brought up.
  static constexpr size_t kMostCores = 6;
  static ScreenLayout cores(std::span<const PartRef> drills);
  /// And of one that is tied to a rig, with the preventer near it, or to a
  /// wellhead.
  static ScreenLayout rig(PartRef rig, PartRef preventer, PartRef mud);
  static ScreenLayout wellhead(PartRef head);
  static ScreenLayout injector(PartRef injector);
  static ScreenLayout waterWell(PartRef well);
  static ScreenLayout thumper(PartRef thumper);
  /// Of a radio mast, with those it hears.
  struct Station {
    PartRef part;
    std::string call;
  };
  static constexpr size_t kMostStations = 4;
  static ScreenLayout mast(PartRef mast, std::string_view call, std::span<const Station> heard);
  static ScreenLayout generator(PartRef generator);
  static ScreenLayout battery(PartRef battery);
  static ScreenLayout solar(PartRef panel);

  /// As the editor keeps it (Sources/LavaForgeCore/HMILayout.swift).
  static std::optional<ScreenLayout> read(std::string_view json);
  std::string written() const;

  friend bool operator==(const ScreenLayout&, const ScreenLayout&) = default;
};

/// The layers under a line of places, side by side, as a thumper hears them.
struct Section {
  static constexpr size_t kAcross = 60, kDown = 50;
  /// m from one to the next.
  static constexpr double kApart = 8;
  static constexpr uint8_t kNothing = 255;
  /// How high the highest of the ground is there, and how high a row is, m.
  float top = 0, tall = 0;
  /// Rock, or kNothing, from the top down for one place after the other.
  std::vector<uint8_t> rocks{};
  friend bool operator==(const Section&, const Section&) = default;
};

/// What a widget shows now.
struct Reading {
  enum class Is : uint8_t { Good, Offline, Nothing };
  float value = 0;
  Is is = Is::Good;
  /// Of a core: how high it begins, m, and the rock from there down.
  float top = 0;
  std::vector<Bed> beds{};
  std::optional<Section> section{};
  friend bool operator==(const Reading&, const Reading&) = default;
};

struct ScreenState {
  ScreenLayout layout;
  /// One for each widget; fewer when they are not known yet.
  std::vector<Reading> readings;
};

/// Where the glass is, of a part whose first cell is at the origin, in cells.
struct ScreenGlass {
  float left = -0.28f, right = 3.28f, low = -0.28f, high = 2.28f, z = 0.46f;
};

/// And the paper of a survey board.
constexpr ScreenGlass kBoardGlass{-0.3f, 7.3f, 2.1f, 7.8f, 0.44f};

}  // namespace forge
