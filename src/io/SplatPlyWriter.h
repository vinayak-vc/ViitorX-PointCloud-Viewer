#pragma once
#include "io/SplatReader.h"
#include <string>

namespace pf {

class SplatPlyWriter {
public:
    // Write a 3DGS binary little-endian .ply file, converting from `currentAxis`
    // back to `targetAxis` (typically the original file axis). Writes atomically
    // via a temporary file + rename.
    static bool write(const std::string& path,
                      const SplatCloudData& data,
                      SplatUpAxis currentAxis,
                      SplatUpAxis targetAxis,
                      std::string* errOut = nullptr);
};

} // namespace pf
