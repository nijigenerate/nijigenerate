#pragma once

#include "fit.hpp"

#include <boost/json/object.hpp>
#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>

namespace nijigenerate::autorig::fit3d::detail {
inline constexpr auto inf = std::numeric_limits<double>::infinity();
inline double mix(double a,double b,double weight) { return a+(b-a)*weight; }
inline double ease(double value) {
    const auto t=std::clamp(value,0.,1.);
    return t*t*(3.-2.*t);
}

struct SectionSample {
    XY center, normal;
    double radius{}, depth{};
};

struct Sections {
    std::vector<XY> centers, normals;
    std::vector<double> radius, depth;
    SectionSample at(double station) const;
};

struct Surface {
    std::string name;
    std::vector<XYZ> points;
    std::vector<Triangle> faces;
    Bytes textured;
    MaskPtr mask;
    std::string zone;
    boost::json::object details;
    std::optional<Sections> sections;
    std::optional<std::array<std::uint8_t,3>> solidRgb;
    bool cutout{};
    MaskPtr frontMask, reverseMask;
    std::vector<XYZ> normals;
    std::vector<XY> uv;
    std::optional<RGB> reverseRgb;
};

FittedMesh fittedMesh(Surface surface,Frame frame);
XYZ projectPoint(XYZ source,Frame frame);
std::vector<XYZ> normals(std::span<const XYZ> points,std::span<const Triangle> faces);

class AnteriorChart {
public:
    AnteriorChart(std::span<const XYZ> points,std::span<const Triangle> faces);
    double sample(XY position,double fallback) const;
private:
    static constexpr int cells_=180;
    XY low_{}, span_{};
    std::vector<double> grid_;
};

std::vector<double> linspace(double begin,double end,std::size_t count);
double interpolate(double x,std::span<const double> coordinates,std::span<const double> values);
double profile(double station,std::span<const XY> points);
double median(std::vector<double> values);
double quantile(std::vector<double> values,double fraction);
std::vector<XY> observedSections(const Mask& mask,std::span<const XY> centers,
    std::span<const XY> normals,double width);
std::vector<double> regularize(std::span<const double> observed,std::span<const double> target,
    std::span<const double> confidence,double smoothing,double ridge=.16);

struct SectionFit {
    std::vector<XY> centers,normals;
    std::vector<double> width;
    boost::json::object metrics;
};
SectionFit fitSections(const Mask& mask,std::span<const XY> centers,std::span<const XY> tangents,
    std::span<const double> prior,double search,double smoothing=3.);
Surface makeLoft(std::string name,MaskPtr mask,std::string zone,Sections sections,
    std::span<const double> frontDepth,std::span<const double> backDepth,boost::json::object metrics,
    std::size_t resolution=40,std::size_t pleats=0);

struct CurveStations {
    std::vector<XYZ> values;
    std::vector<XY> tangents;
};
CurveStations curveStations(std::span<const XYZ> joints,std::span<const double> stations);
Surface fitLimb(std::string name,MaskPtr mask,std::span<const XYZ> joints,const boost::json::object& geometry,
    double radius,std::string zone="anatomy",std::size_t count=45,bool endClose=false,bool seatedRoot=false);

struct AxialSection {
    std::vector<XY> centers;
    std::vector<double> width,centerDepth,front,rear;
};
struct AxialFit {
    Surface loft;
    AxialSection section;
};
AxialFit fitAxial(std::string name,MaskPtr mask,std::span<const double> ys,
    std::span<const double> xs,std::span<const double> radii,std::span<const double> centerDepth,
    const std::array<std::vector<XY>,2>& depthProfiles,std::string zone,
    std::span<const double> depthReference={},std::size_t pleats=0);
double ellipseDepth(const AxialSection& section,XY xy,bool anterior=true);

struct ShapeOutline {
    std::vector<XY> points;
    std::vector<Triangle> triangles;
    std::vector<std::array<std::uint32_t,2>> boundary;
    std::vector<double> distance;
};
Bytes resizeAlpha(const Image& image,std::size_t width,std::size_t height,bool box=false);
ShapeOutline shapeOutline(const Mask& mask,double maximum=66.,double threshold=.40);
using SectionDepth = std::function<std::array<std::vector<double>,2>(
    std::span<const XY>,std::span<const double>)>;
Surface maskVolume(std::string name,MaskPtr mask,std::string zone,const SectionDepth& section,
    double resolution=66.,double threshold=.40);
Surface scalpShell(std::span<const XYZ> points,std::span<const Triangle> triangles,MaskPtr mask,
    double headWidth,double headHeight,double chinY);

struct VisibleSections {
    std::vector<XY> centers;
    std::vector<double> widths;
    std::size_t visibleBoundaries{}, completeSections{}, priorOnlySections{};
};
VisibleSections fitVisible(const Mask* mask,std::span<const XY> centers,std::span<const XY> normals,
    std::span<const double> prior,std::span<const Mask* const> occluders,double smoothing,
    std::span<const std::uint8_t> lock,bool followOutline,std::span<const double> stations);
}
