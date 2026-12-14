#pragma once
#include "geometry.hpp"
#include <tuple>

namespace nijigenerate::autorig::fit3d::detail {
struct PartCuts {
    std::vector<double> station,across;
    std::vector<XYZ> profile;
};

PartCuts cuts(const Part& part,XY axis);

class M40TemplateFit {
public:
    explicit M40TemplateFit(const Template& model) : model_(model) {}
    XY partAxis(std::string_view name) const;
    Surface makeSurface(std::string_view templateName,std::string name,std::vector<XYZ> points,
        const Surface& guide,const boost::json::object& details={}) const;
    Surface fit(std::string_view templateName,const Surface& guide,XY interval={0.,1.},std::string name={});
private:
    const Template& model_;
    std::map<std::tuple<std::string,double,double>,PartCuts> profiles_;
};
}
