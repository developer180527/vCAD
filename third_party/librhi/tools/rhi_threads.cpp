// SPDX-License-Identifier: MIT OR Apache-2.0
// Copyright (c) 2026 Venu Gopal
// rhi_threads — the thread-group sizes of compiled shader entry points
// (RHI-037).
//
//   rhi_threads list <module.spv | module.dxil>
//       prints each entry's size as JSON (a DXIL module has one entry: "").
//   rhi_threads pack <out.metallib> <in.metallib> <module.spv>
//       wraps a metallib in the sized package the Metal backend reads, with
//       the sizes of the same source compiled to SPIR-V (all entries in one
//       module: slangc -target spirv -fvk-use-entrypoint-name, no -entry).
//       A module with no compute entries gets an empty size table.
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "common/shader_reflect.h"

using namespace rhi::common;

static std::vector<std::byte> load(const char* path) {
    std::ifstream f(path, std::ios::binary);
    std::vector<char> raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::vector<std::byte> out(raw.size());
    std::memcpy(out.data(), raw.data(), raw.size());
    return out;
}

static std::optional<std::vector<EntryThreads>> sizes(const std::vector<std::byte>& code) {
    if (auto all = spirvThreadGroups(code)) return all;
    if (auto one = dxilThreadGroup(code)) return std::vector<EntryThreads>{{"", *one}};
    return std::nullopt;
}

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "list") == 0) {
        auto all = sizes(load(argv[2]));
        if (!all) {
            std::fprintf(stderr, "rhi_threads: %s is neither SPIR-V nor DXIL with a thread-group size\n", argv[2]);
            return 1;
        }
        std::printf("{");
        for (size_t i = 0; i < all->size(); ++i)
            std::printf("%s\n  \"%s\": [%u, %u, %u]", i ? "," : "", (*all)[i].name.c_str(), (*all)[i].size[0],
                        (*all)[i].size[1], (*all)[i].size[2]);
        std::printf("\n}\n");
        return 0;
    }
    if (argc == 5 && std::strcmp(argv[1], "pack") == 0) {
        const std::vector<std::byte> lib = load(argv[3]);
        auto all = spirvThreadGroups(load(argv[4]));
        // A module with no compute entries (vertex and fragment only) packs
        // with an empty table: one build rule serves every shader file.
        if (lib.empty() || !all) {
            std::fprintf(stderr, "rhi_threads: need a metallib and the same source as a SPIR-V module\n");
            return 1;
        }
        const std::vector<std::byte> out = writeMetalPackage(lib, *all);
        std::ofstream(argv[2], std::ios::binary).write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
        return 0;
    }
    std::fprintf(stderr, "usage: rhi_threads list <module.spv|.dxil>\n"
                         "       rhi_threads pack <out.metallib> <in.metallib> <module.spv>\n");
    return 2;
}
