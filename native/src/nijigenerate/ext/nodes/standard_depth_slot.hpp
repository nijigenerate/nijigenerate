#pragma once

#include <cstdint>
#include <string_view>

namespace nijigenerate::ext::nodes {

// Stored in INX. Keep the numeric values stable across template revisions.
enum class StandardDepthSlot : std::uint8_t {
    None = 0, Pelvis = 1, Spine = 2, Chest = 3, Neck = 4, Head = 5,
    ClavicleL = 6, ShinL = 7, ShinR = 8, ClavicleR = 9,
    UpperArmL = 10, UpperArmR = 11, ForearmL = 12, ForearmR = 13,
    HandL = 14, HandR = 15, ThighL = 16, ThighR = 17, FootL = 18, FootR = 19
};

struct StandardDepthSlotSpec {
    StandardDepthSlot slot;
    std::string_view templateKey;
    std::string_view endpoint;
};

inline constexpr StandardDepthSlotSpec standardDepthSlots[] = {
    {StandardDepthSlot::Pelvis, "Pelvis", "waist"},
    {StandardDepthSlot::Spine, "Spine", "chest"},
    {StandardDepthSlot::Chest, "Chest", "neck_base"},
    {StandardDepthSlot::Neck, "Neck", "head_root"},
    {StandardDepthSlot::Head, "Head", "head_top"},
    {StandardDepthSlot::ClavicleL, "Clavicle.L", "shoulder.L"},
    {StandardDepthSlot::ClavicleR, "Clavicle.R", "shoulder.R"},
    {StandardDepthSlot::UpperArmL, "UpperArm.L", "elbow.L"},
    {StandardDepthSlot::UpperArmR, "UpperArm.R", "elbow.R"},
    {StandardDepthSlot::ForearmL, "Forearm.L", "wrist.L"},
    {StandardDepthSlot::ForearmR, "Forearm.R", "wrist.R"},
    {StandardDepthSlot::HandL, "Hand.L", "hand_tip.L"},
    {StandardDepthSlot::HandR, "Hand.R", "hand_tip.R"},
    {StandardDepthSlot::ThighL, "Thigh.L", "knee.L"},
    {StandardDepthSlot::ThighR, "Thigh.R", "knee.R"},
    {StandardDepthSlot::ShinL, "Shin.L", "ankle.L"},
    {StandardDepthSlot::ShinR, "Shin.R", "ankle.R"},
    {StandardDepthSlot::FootL, "Foot.L", "foot_tip.L"},
    {StandardDepthSlot::FootR, "Foot.R", "foot_tip.R"}
};

} // namespace nijigenerate::ext::nodes
