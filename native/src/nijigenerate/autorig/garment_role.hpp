#pragma once

#include <string_view>

namespace nijigenerate::autorig::garment {

inline bool jacketPanel(std::string_view name, char separator) {
    const auto word = name.substr(0, name.find(separator));
    if (word != "jacket" && word != "ジャケット") return false;
    name.remove_prefix(word.size());
    while (!name.empty()) {
        name.remove_prefix(1);
        const auto qualifier = name.substr(0, name.find(separator));
        if (qualifier == "sleeve" || qualifier == "sleeves" || qualifier == "cuff" ||
            qualifier == "cuffs" || qualifier == "hem" || qualifier == "string" ||
            qualifier == "tie" || qualifier == "cord" || qualifier == "袖" ||
            qualifier == "裾" || qualifier == "紐") return false;
        name.remove_prefix(qualifier.size());
    }
    return true;
}

}
