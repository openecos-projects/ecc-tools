#pragma once

namespace sfs {

inline constexpr double EPS0 = 8.854e-3;

struct Point2D {
  double x = 0.0;
  double y = 0.0;

  constexpr Point2D() = default;
  constexpr Point2D(double x_, double y_) : x(x_), y(y_) {}
  constexpr bool operator==(const Point2D&) const = default;
};

struct ElevationBand {
  double z0 = 0.0;
  double z1 = 0.0;

  constexpr ElevationBand() = default;
  constexpr ElevationBand(double z0_, double z1_) : z0(z0_), z1(z1_) {}
  constexpr bool operator==(const ElevationBand&) const = default;
};

struct Box2D {
  double xl = 0.0;
  double zl = 0.0;
  double xr = 0.0;
  double zr = 0.0;
  int tag = 0;

  constexpr Box2D() = default;
  constexpr Box2D(double xl_, double zl_, double xr_, double zr_, int tag_ = 0)
      : xl(xl_), zl(zl_), xr(xr_), zr(zr_), tag(tag_) {}
  constexpr bool operator==(const Box2D&) const = default;
};

struct Box3D {
  double xl = 0.0;
  double yl = 0.0;
  double zl = 0.0;
  double xr = 0.0;
  double yr = 0.0;
  double zr = 0.0;
  int tag = 0;

  constexpr Box3D() = default;
  constexpr Box3D(
      double xl_, double yl_, double zl_, double xr_, double yr_, double zr_, int tag_ = 0)
      : xl(xl_), yl(yl_), zl(zl_), xr(xr_), yr(yr_), zr(zr_), tag(tag_) {}
  constexpr bool operator==(const Box3D&) const = default;
};

struct DielectricLayer {
  double z0 = 0.0;
  double z1 = 0.0;
  double er = 1.0;

  constexpr DielectricLayer() = default;
  constexpr DielectricLayer(double z0_, double z1_, double er_)
      : z0(z0_), z1(z1_), er(er_) {}
  constexpr bool operator==(const DielectricLayer&) const = default;
};

struct DielectricBox2D {
  Box2D box{};
  double er = 1.0;
  int priority = 0;

  constexpr DielectricBox2D() = default;
  constexpr DielectricBox2D(Box2D box_, double er_, int priority_ = 0)
      : box(box_), er(er_), priority(priority_) {}
  constexpr DielectricBox2D(
      double xl_, double zl_, double xr_, double zr_, double er_, int priority_ = 0)
      : box(xl_, zl_, xr_, zr_), er(er_), priority(priority_) {}
  constexpr bool operator==(const DielectricBox2D&) const = default;
};

struct DielectricBox3D {
  Box3D box{};
  double er = 1.0;
  int priority = 0;

  constexpr DielectricBox3D() = default;
  constexpr DielectricBox3D(Box3D box_, double er_, int priority_ = 0)
      : box(box_), er(er_), priority(priority_) {}
  constexpr DielectricBox3D(double xl_,
                            double yl_,
                            double zl_,
                            double xr_,
                            double yr_,
                            double zr_,
                            double er_,
                            int priority_ = 0)
      : box(xl_, yl_, zl_, xr_, yr_, zr_), er(er_), priority(priority_) {}
  constexpr bool operator==(const DielectricBox3D&) const = default;
};

}  // namespace sfs
