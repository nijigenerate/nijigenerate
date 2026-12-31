#pragma once

#include "controls_frame.hpp"

namespace nijigenerate::autorig::deterministic::controls_detail {

// Actual lexical arithmetic with explicit captures; mechanism/delegate integration is still gated.
contracts::Point2 localBendDisplacement(contracts::Point2 point, double x, double y,
    const Frame& localFrame);
contracts::Point2 irisDisplacement(double x, double y, const Frame& eye, double height);
contracts::Point2 eyebrowDisplacement(contracts::Point2 point, double x, double y, const Frame& eye);
contracts::Point2 mouthDisplacement(contracts::Point2 point, double x, double expression,
    const Frame& mouthFrame, double height);

} // namespace nijigenerate::autorig::deterministic::controls_detail
