#pragma once
#include "geometry.hpp"

namespace nijigenerate::autorig::fit3d::detail {
XYZ skinBetween(XYZ base,XYZ child,double station,double start,double end);

class SmoothMap {
public:
    SmoothMap(std::vector<double> knots,std::vector<double> values);
    double operator()(double station) const;
private:
    std::vector<double> knots_,values_,tangents_;
};

struct MeshView {
    std::span<const XYZ> points;
    std::span<const Triangle> faces;
};

class M40Slices {
public:
    explicit M40Slices(std::span<const MeshView> parts,std::vector<double> rows={});
    XYZ at(double y) const;
    XY depthBounds(double y) const;
    const std::vector<double>& rows() const { return rows_; }
private:
    std::vector<double> rows_;
    std::array<std::vector<double>,3> profile_;
    std::array<std::vector<double>,2> sagittal_;
};

class LegRegistration {
public:
    LegRegistration(std::vector<double> sourceKnots,std::vector<double> targetKnots,
        std::array<XYZ,3> sourceJoints,std::array<XYZ,3> targetJoints,M40Slices shape,
        XY thighScale,XY shinScale,XY kneeToCalf,double attachmentEnd);
    XY scalesAt(double y) const;
    XYZ warp(XYZ source) const;
    double depth(double sourceY,double sourceZ) const;
    const M40Slices& shape() const { return shape_; }
    double attachmentEnd() const { return attachmentEnd_; }
    double sourceCenter(double y) const { return sourceX_(y); }
    void setOutline(std::vector<double> stations,std::array<std::vector<double>,2> correction);
private:
    SmoothMap height_,sourceX_,sourceZ_,targetX_,targetZ_;
    M40Slices shape_;
    XY thighScale_,shinScale_,kneeToCalf_;
    double attachmentEnd_;
    std::vector<double> outlineStations_;
    std::array<std::vector<double>,2> outlineCorrection_;
};

struct FootRegistration {
    M40Slices shape;
    XY bounds;
    Sections sections;
    double start{},depthScale{},ankleZ{},ankleY{};
    const LegRegistration* leg{};
    XYZ warp(XYZ source) const;
};

class NeckRegistration {
public:
    NeckRegistration(const Template& stock,MeshView targetHead, const SmoothMap& height,
        std::function<XYZ(XYZ)> trunk);
    XYZ warp(XYZ source) const;
    double contactY() const { return contactY_; }
private:
    std::function<XYZ(XYZ)> trunk_;
    XY sourceCenter_{},targetCenter_{};
    double top_{},base_{},headScale_{},offsetY_{},contactY_{};
};
}
