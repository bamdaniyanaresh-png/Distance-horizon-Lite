#pragma once

#include <cstdint>
#include <string_view>

namespace bedrocktools {

inline constexpr std::string_view Name = "LodLite";
inline constexpr std::string_view Author = "LodLite contributors";
inline constexpr std::string_view Description = "Distance-based level of detail: far chunks are drawn with fewer faces (Minecraft Bedrock, LeviLauncher).";
inline constexpr std::string_view Version = "0.1.0";
inline constexpr std::uint32_t SdkVersion = 1;
inline constexpr std::string_view RuntimeLibrary = "libLodLite.so";

}
