#pragma once

#include "voxel/cms/water_map.hpp"

#include <algorithm>
#include <cmath>

namespace cms::water {

// The lattice of `n` intervals per face edge, one slot per (face, i, j).
// A vertex on a seam has a slot on each face that holds it (two, or three
// at a cube corner); the flood keeps them in step.
struct Lattice {
  u32 n, side;

  size_t slot(u32 face, u32 i, u32 j) const { return (size_t(face) * side + j) * side + i; }
  size_t slots() const { return size_t(6) * side * side; }

  // Integer cube coordinates of a slot, each in [-n, n] by steps of 2, as
  // erosion.cpp's lattice(): equal coordinates are the same vertex.
  std::array<i32, 3> cube(u32 face, u32 i, u32 j) const {
    std::array<i32, 3> c;
    const u32 axis = face / 2;
    c[axis] = face % 2 ? -i32(n) : i32(n);
    c[(axis + 1) % 3] = i32(2 * i) - i32(n);
    c[(axis + 2) % 3] = i32(2 * j) - i32(n);
    return c;
  }

  // Every slot of the vertex at `slot`, itself included, lowest face first.
  u32 twins(u32 face, u32 i, u32 j, size_t out[3]) const {
    const auto c = cube(face, i, j);
    u32 count = 0;
    for (u32 f = 0; f < 6; ++f) {
      const u32 axis = f / 2;
      if (c[axis] != (f % 2 ? -i32(n) : i32(n))) continue;
      const u32 ti = u32((c[(axis + 1) % 3] + i32(n)) / 2);
      const u32 tj = u32((c[(axis + 2) % 3] + i32(n)) / 2);
      out[count++] = slot(f, ti, tj);
    }
    return count;
  }
  bool onSeam(u32 i, u32 j) const { return i == 0 || j == 0 || i == n || j == n; }
};

// Lattice helpers over the flat slot index.
inline std::array<u32, 3> locate(const Lattice& lat, size_t s) {
  const size_t perFace = size_t(lat.side) * lat.side;
  const size_t rest = s % perFace;
  return {u32(s / perFace), u32(rest % lat.side), u32(rest / lat.side)};
}

// Every slot of the vertex at `s`, itself included.
template <class Visit> void forTwins(const Lattice& lat, size_t s, Visit&& visit) {
  const auto [face, i, j] = locate(lat, s);
  if (!lat.onSeam(i, j)) {
    visit(s);
    return;
  }
  size_t twin[3];
  const u32 n = lat.twins(face, i, j, twin);
  for (u32 k = 0; k < n; ++k) visit(twin[k]);
}

// Every slot sharing a face quad with `s` on its own face. A seam vertex's
// other slots, which callers always handle together, reach across the seam.
template <class Visit> void forNeighbours(const Lattice& lat, size_t s, Visit&& visit) {
  const auto [face, i, j] = locate(lat, s);
  for (i32 dj = -1; dj <= 1; ++dj)
    for (i32 di = -1; di <= 1; ++di) {
      const i32 ni = i32(i) + di, nj = i32(j) + dj;
      if ((!di && !dj) || ni < 0 || nj < 0 || ni > i32(lat.n) || nj > i32(lat.n)) continue;
      visit(lat.slot(face, u32(ni), u32(nj)));
    }
}

// Solid angle of a rectangle on a unit cube face, integrated between the
// midpoints to adjacent vertices. Edge and corner vertices own pieces on
// two or three faces. A partially wet cell contributes only its wet pieces.
inline double footprint(const Lattice& lat, u32 slot, double radius) {
  const auto integral = [](double u, double v) {
    return std::atan2(u * v, std::sqrt(1 + u * u + v * v));
  };
  double omega = 0;
  forTwins(lat, slot, [&](size_t t) {
    const auto [face, i, j] = water::locate(lat, t);
    const double step = 1.0 / lat.n;
    const double u = 2 * i * step - 1, v = 2 * j * step - 1;
    const double l = std::max(-1.0, u - step), r = std::min(1.0, u + step);
    const double b = std::max(-1.0, v - step), a = std::min(1.0, v + step);
    omega += integral(r, a) - integral(l, a) - integral(r, b) + integral(l, b);
  });
  return omega * radius * radius;
}

} // namespace cms::water
