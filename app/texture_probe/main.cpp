// texture_probe — decode the game's textures + atlas + font metadata.
//
// 1. res/locations/arena/: decode the atlas texture (try .webp, then .ktx,
//    then .dds) -> dimensions + pixel stats; save RGBA as PNG to
//    reference/extracted/textures/arena_atlas.png.
// 2. res/fight/: decode ui.png + parse ui.json -> frame count + first 10.
// 3. res/ui/: parse font-en.fnt -> char count + first 10 chars.
// 4. res/locations/dojo/: decode the dojo atlas texture -> report + save PNG.
// 5. res/ui/controller: decode the controller atlas -> report + save PNG.
// 6. res/ui/shop + profile: decode both atlases -> dump every frame as PNG
//    to reference/traces/ui/frames/ (real decoded art).
//
// Usage: texture_probe [res_root]
// Defaults to reference/www/res at the repo root.

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <algorithm>
#include <map>

#include "atlas.hpp"
#include "font.hpp"
#include "texture.hpp"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "third_party/stb_image_write.h"

namespace {

constexpr const char* kDefaultRes = "reference/www/res";

std::vector<std::uint8_t> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        throw std::runtime_error("cannot open " + path);
    }
    const std::streamsize size = in.tellg();
    in.seekg(0, std::ios::beg);
    std::vector<std::uint8_t> data(static_cast<std::size_t>(size));
    in.read(reinterpret_cast<char*>(data.data()), size);
    if (!in) {
        throw std::runtime_error("cannot read " + path);
    }
    return data;
}

void ensure_dir(const std::string& dir) {
    std::filesystem::create_directories(dir);
}

struct pixel_stats {
    double avg_r = 0, avg_g = 0, avg_b = 0, avg_a = 0;
    std::size_t unique_colors = 0;
    bool has_alpha = false;        // any pixel with a < 255
    std::size_t transparent = 0;   // count of a == 0
    std::size_t nontrivial = 0;    // pixels that are not pure black or pure white
};

pixel_stats compute_stats(const sf2::data::Texture& tex) {
    pixel_stats s;
    const std::size_t n = static_cast<std::size_t>(tex.w) * tex.h;
    std::vector<std::uint8_t> seen(256 * 256 * 256, 0);
    std::uint64_t rsum = 0, gsum = 0, bsum = 0, asum = 0;
    bool any_alpha = false;
    std::size_t transparent = 0;
    std::size_t nontrivial = 0;
    std::size_t unique = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const std::uint8_t* p = &tex.rgba[i * 4];
        rsum += p[0];
        gsum += p[1];
        bsum += p[2];
        asum += p[3];
        if (p[3] < 255) {
            any_alpha = true;
        }
        if (p[3] == 0) {
            ++transparent;
        }
        if (!(p[0] == 0 && p[1] == 0 && p[2] == 0) &&
            !(p[0] == 255 && p[1] == 255 && p[2] == 255)) {
            ++nontrivial;
        }
        const std::uint32_t key = (std::uint32_t(p[0]) << 16) | (std::uint32_t(p[1]) << 8) | p[2];
        if (seen[key] == 0) {
            seen[key] = 1;
            ++unique;
        }
    }
    s.avg_r = static_cast<double>(rsum) / n;
    s.avg_g = static_cast<double>(gsum) / n;
    s.avg_b = static_cast<double>(bsum) / n;
    s.avg_a = static_cast<double>(asum) / n;
    s.unique_colors = unique;
    s.has_alpha = any_alpha;
    s.transparent = transparent;
    s.nontrivial = nontrivial;
    return s;
}

void print_stats(const std::string& label, const sf2::data::Texture& tex) {
    const pixel_stats s = compute_stats(tex);
    std::cout << "  " << label << ": " << tex.w << "x" << tex.h << "\n";
    std::cout << "    avg RGBA: (" << s.avg_r << ", " << s.avg_g << ", " << s.avg_b << ", "
              << s.avg_a << ")\n";
    std::cout << "    unique colors: " << s.unique_colors
              << "  alpha present: " << (s.has_alpha ? "yes" : "no")
              << "  transparent px: " << s.transparent
              << "  non-black/white px: " << s.nontrivial << "\n";
}

void save_png(const std::string& path, const sf2::data::Texture& tex) {
    ensure_dir(std::filesystem::path(path).parent_path().string());
    const int ok = stbi_write_png(path.c_str(), tex.w, tex.h, 4, tex.rgba.data(),
                                  tex.w * 4);
    if (!ok) {
        throw std::runtime_error("stbi_write_png failed for " + path);
    }
    std::cout << "  saved " << path << "\n";
}

// Tries .webp, then .ktx, then .dds for a given base path (no extension).
// The game's file names carry hash suffixes (e.g. arena.7995a5ab.webp), so
// each candidate is resolved by directory scan for "<base>.*<ext>".
sf2::data::Texture decode_atlas(const std::string& base) {
    const std::string dir = std::filesystem::path(base).parent_path().string();
    const std::string stem = std::filesystem::path(base).filename().string();
    const std::vector<std::string> tries = {".webp", ".ktx", ".dds"};
    std::vector<std::string> errors;
    for (const std::string& ext : tries) {
        // Find "<stem>.*<ext>" in the directory.
        std::string found;
        for (const auto& entry : std::filesystem::directory_iterator(dir)) {
            const std::string name = entry.path().filename().string();
            const std::string e = entry.path().extension().string();
            if (name.rfind(stem + ".", 0) == 0 && e == ext) {
                found = entry.path().string();
                break;
            }
        }
        if (found.empty()) {
            errors.push_back(stem + ".*" + ext);
            continue;
        }
        sf2::data::Texture tex;
        if (sf2::data::decode_texture(found, tex)) {
            std::cout << "  decoded from: " << found << "\n";
            return tex;
        }
        errors.push_back(found);
    }
    std::string msg = "cannot decode atlas " + base + " (tried";
    for (const std::string& e : errors) {
        msg += " " + e;
    }
    msg += ")";
    throw std::runtime_error(msg);
}

// --- task 1: arena atlas -----------------------------------------------------

void probe_arena(const std::string& res_root, const std::string& out_dir) {
    const std::string arena_dir = res_root + "/locations/arena";
    std::cout << "=== 1. arena atlas ===\n";
    const std::string base = arena_dir + "/arena";
    sf2::data::Texture tex = decode_atlas(base);
    print_stats("arena atlas", tex);

    // Sanity: dims must match the atlas JSON meta.size.
    const std::vector<std::uint8_t> json = read_file(base + ".ca2949ef.json");
    const sf2::data::atlas a = sf2::data::atlas_parse(json.data(), json.size());
    std::cout << "  atlas json meta.size: " << a.w << "x" << a.h
              << "  frames: " << a.frames.size() << "\n";
    if (a.w != tex.w || a.h != tex.h) {
        throw std::runtime_error("SANITY FAIL: decoded dims " + std::to_string(tex.w) + "x" +
                                 std::to_string(tex.h) + " != atlas meta " + std::to_string(a.w) +
                                 "x" + std::to_string(a.h));
    }
    std::cout << "  sanity: dims match atlas meta.size\n";

    save_png(out_dir + "/arena_atlas.png", tex);
    std::cout << "\n";
}

// --- task 2: fight ui --------------------------------------------------------

void probe_fight_ui(const std::string& res_root, const std::string& out_dir) {
    const std::string fight_dir = res_root + "/fight";
    std::cout << "=== 2. fight ui ===\n";

    const sf2::data::Texture ui = [&] {
        sf2::data::Texture t;
        if (!sf2::data::decode_texture(fight_dir + "/ui.62bee150.png", t)) {
            throw std::runtime_error("cannot decode ui.62bee150.png");
        }
        return t;
    }();
    print_stats("ui.png", ui);

    const std::vector<std::uint8_t> json = read_file(fight_dir + "/ui.4c9e126b.json");
    const sf2::data::atlas a = sf2::data::atlas_parse(json.data(), json.size());
    std::cout << "  frame count: " << a.frames.size() << "\n";
    const int shown = a.frames.size() < 10 ? static_cast<int>(a.frames.size()) : 10;
    for (int i = 0; i < shown; ++i) {
        const sf2::data::atlas_frame& f = a.frames[static_cast<std::size_t>(i)];
        std::cout << "    " << i + 1 << ". " << f.name << "  rect=(" << f.x << "," << f.y << ","
                  << f.w << "x" << f.h << ")  rotated=" << (f.rotated ? "yes" : "no")
                  << "  trimmed=" << (f.trimmed ? "yes" : "no") << "\n";
    }
    // Sanity: ui.png dims must match the atlas meta.size.
    if (a.w != ui.w || a.h != ui.h) {
        throw std::runtime_error("SANITY FAIL: ui.png " + std::to_string(ui.w) + "x" +
                                 std::to_string(ui.h) + " != ui.json meta " + std::to_string(a.w) +
                                 "x" + std::to_string(a.h));
    }
    std::cout << "  sanity: ui.png dims match ui.json meta.size\n";
    save_png(out_dir + "/decoded_fight_ui.png", ui);
    std::cout << "\n";
}

// --- task 7: independent reference decoder outputs (PNG/WebP/DDS parity) -----
// Saves the native decode of real shipped files so `harness/asset_parity.py`
// can compare them pixel-for-pixel with Pillow/libwebp (independent decoders).
// WebP outputs are already saved by probe_arena/probe_dojo; this adds the
// indexed-color fight/ui PNG and real DDS item samples (BC3, the shipped DDS
// format).
void probe_decoder_samples(const std::string& res_root, const std::string& out_dir) {
    std::cout << "=== 7. decoder parity outputs ===\n";
    const char* dds_samples[] = {
        "items/images-1x/img_bag_coins_platinum.0d1beef1.dds",
        "items/images-1x/img_bag_jewels_zone7.6d045ab3.dds",
        "items/images-1x/img_bag_coins_zone7.0d0f0f29.dds",
    };
    int idx = 0;
    for (const char* rel : dds_samples) {
        ++idx;
        const std::string path = res_root + "/" + rel;
        sf2::data::Texture tex;
        if (!sf2::data::decode_texture(path, tex)) {
            throw std::runtime_error(std::string("cannot decode DDS sample ") + path);
        }
        print_stats(std::string("dds") + std::to_string(idx), tex);
        save_png(out_dir + "/decoded_dds_item_" + std::to_string(idx) + ".png", tex);
    }
    std::cout << "\n";
}

// --- task 3: font ------------------------------------------------------------

void probe_font(const std::string& res_root) {
    const std::string ui_dir = res_root + "/ui";
    std::cout << "=== 3. font-en ===\n";
    const std::vector<std::uint8_t> fnt = read_file(ui_dir + "/font-en.7043b83b.fnt");
    const sf2::data::font f = sf2::data::font_parse(fnt.data(), fnt.size());
    std::cout << "  lineHeight=" << f.line_height << "  base=" << f.base
              << "  page=\"" << f.page << "\"  scale=" << f.scale_w << "x" << f.scale_h << "\n";
    std::cout << "  char count: " << f.chars.size() << "\n";
    const int shown = f.chars.size() < 10 ? static_cast<int>(f.chars.size()) : 10;
    for (int i = 0; i < shown; ++i) {
        const sf2::data::font_char& c = f.chars[static_cast<std::size_t>(i)];
        const std::string printable = c.id >= 32 && c.id < 127
                                          ? std::string(1, static_cast<char>(c.id))
                                          : "?";
        std::cout << "    id=" << c.id << " ('" << printable << "')  rect=(" << c.x << "," << c.y
                  << "," << c.w << "x" << c.h << ")  xoff=" << c.xoffset
                  << "  yoff=" << c.yoffset << "  xadv=" << c.xadvance << "\n";
    }
    std::cout << "\n";
}

// --- task 4: dojo atlas ------------------------------------------------------

void probe_dojo(const std::string& res_root, const std::string& out_dir) {
    const std::string dojo_dir = res_root + "/locations/dojo";
    std::cout << "=== 4. dojo atlas ===\n";
    const std::string base = dojo_dir + "/dojo";
    sf2::data::Texture tex = decode_atlas(base);
    print_stats("dojo atlas", tex);

    const std::vector<std::uint8_t> json = read_file(base + ".d31b1e71.json");
    const sf2::data::atlas a = sf2::data::atlas_parse(json.data(), json.size());
    std::cout << "  atlas json meta.size: " << a.w << "x" << a.h
              << "  frames: " << a.frames.size() << "\n";
    if (a.w != tex.w || a.h != tex.h) {
        throw std::runtime_error("SANITY FAIL: decoded dims " + std::to_string(tex.w) + "x" +
                                 std::to_string(tex.h) + " != atlas meta " + std::to_string(a.w) +
                                 "x" + std::to_string(a.h));
    }
    std::cout << "  sanity: dims match atlas meta.size\n";

    save_png(out_dir + "/dojo_atlas.png", tex);
    std::cout << "\n";
}

// --- task 5: controller atlas (ui/controller) --------------------------------
// Decodes the ui/controller atlas (ktx ASTC / dds BCn) and saves it as PNG
// so the pad art (JoystickContainer_norm etc.) can be inspected offline.
void probe_controller(const std::string& res_root, const std::string& out_dir) {
    const std::string ctrl_dir = res_root + "/ui";
    std::cout << "=== 5. controller atlas ===\n";
    const std::string base = ctrl_dir + "/controller";
    sf2::data::Texture tex = decode_atlas(base);
    print_stats("controller atlas", tex);

    // Locate the matching json (controller.<hash>.json) for the sanity check.
    std::string json_path;
    for (const auto& entry : std::filesystem::directory_iterator(ctrl_dir)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("controller.", 0) == 0 && entry.path().extension().string() == ".json") {
            json_path = entry.path().string();
            break;
        }
    }
    if (!json_path.empty()) {
        const std::vector<std::uint8_t> json = read_file(json_path);
        const sf2::data::atlas a = sf2::data::atlas_parse(json.data(), json.size());
        std::cout << "  atlas json meta.size: " << a.w << "x" << a.h
                  << "  frames: " << a.frames.size() << "\n";
        if (a.w != tex.w || a.h != tex.h) {
            throw std::runtime_error("SANITY FAIL: decoded dims " + std::to_string(tex.w) + "x" +
                                     std::to_string(tex.h) + " != atlas meta " +
                                     std::to_string(a.w) + "x" + std::to_string(a.h));
        }
        std::cout << "  sanity: dims match atlas meta.size\n";
    }
    save_png(out_dir + "/controller_atlas.png", tex);
    std::cout << "\n";
}

// --- task 6: shop + profile atlas frames (ui/) -------------------------------
// Decodes the shop + profile atlases (ktx ASTC) and dumps every frame as an
// individual PNG into reference/traces/ui/frames/<prefix>_<name>.png so the
// real decoded art replaces any synthetic placeholder dumps there.
void probe_ui_frames(const std::string& res_root, const std::string& out_dir) {
    const std::string ui_dir = res_root + "/ui";
    const char* prefixes[] = {"shop", "profile"};
    for (const char* prefix : prefixes) {
        std::cout << "=== " << prefix << " atlas frames ===\n";
        const std::string base = ui_dir + "/" + prefix;
        sf2::data::Texture tex = decode_atlas(base);
        print_stats(std::string(prefix) + " atlas", tex);

        // Locate the matching json (<prefix>.<hash>.json).
        std::string json_path;
        for (const auto& entry : std::filesystem::directory_iterator(ui_dir)) {
            const std::string name = entry.path().filename().string();
            if (name.rfind(std::string(prefix) + ".", 0) == 0 &&
                entry.path().extension().string() == ".json") {
                json_path = entry.path().string();
                break;
            }
        }
        if (json_path.empty()) {
            throw std::runtime_error("atlas json missing for " + base);
        }
        const std::vector<std::uint8_t> json = read_file(json_path);
        const sf2::data::atlas a = sf2::data::atlas_parse(json.data(), json.size());
        std::cout << "  atlas json meta.size: " << a.w << "x" << a.h
                  << "  frames: " << a.frames.size() << "\n";
        if (a.w != tex.w || a.h != tex.h) {
            throw std::runtime_error("SANITY FAIL: decoded dims " + std::to_string(tex.w) +
                                     "x" + std::to_string(tex.h) + " != atlas meta " +
                                     std::to_string(a.w) + "x" + std::to_string(a.h));
        }
        std::cout << "  sanity: dims match atlas meta.size\n";

        // Dump each frame: crop the atlas rect into its own RGBA texture.
        // Rotated frames (TexturePacker CW packing) are un-rotated here so
        // the PNG shows the sprite upright.
        const std::string frame_dir = out_dir + "/frames";
        ensure_dir(frame_dir);
        std::size_t saved = 0;
        for (const auto& f : a.frames) {
            if (f.w <= 0 || f.h <= 0) continue;
            sf2::data::Texture ft;
            ft.w = f.rotated ? f.h : f.w;
            ft.h = f.rotated ? f.w : f.h;
            ft.rgba.assign(static_cast<std::size_t>(ft.w) * ft.h * 4, 0);
            for (int y = 0; y < f.h; ++y) {
                for (int x = 0; x < f.w; ++x) {
                    const std::size_t src =
                        (static_cast<std::size_t>(f.y + y) * tex.w + (f.x + x)) * 4;
                    if (src + 3 >= tex.rgba.size()) continue;
                    const int dx = f.rotated ? y : x;
                    const int dy = f.rotated ? x : y;
                    const std::size_t dst =
                        (static_cast<std::size_t>(dy) * ft.w + dx) * 4;
                    ft.rgba[dst + 0] = tex.rgba[src + 0];
                    ft.rgba[dst + 1] = tex.rgba[src + 1];
                    ft.rgba[dst + 2] = tex.rgba[src + 2];
                    ft.rgba[dst + 3] = tex.rgba[src + 3];
                }
            }
            // Filename: <prefix>_<name with '/' -> '_'>.png
            std::string fname = f.name;
            for (char& c : fname) {
                if (c == '/') c = '_';
            }
            save_png(frame_dir + "/" + prefix + "_" + fname + ".png", ft);
            ++saved;
        }
        std::cout << "  dumped " << saved << " frame PNGs to " << frame_dir << "\n\n";
    }
}

// --- task 8: KTX/ASTC independent decoder samples ----------------------------
// Saves native decodes of shipped KTX samples covering ASTC block formats
// (5x4, 8x6, 8x8, 12x12) so harness/asset_parity.py can compare against
// texture2ddecoder's independent ASTC decoder (RGBA, ±1 rounding tolerated).
void probe_ktx_samples(const std::string& res_root, const std::string& out_dir) {
    std::cout << "=== 8. KTX/ASTC decoder samples ===\n";
    const struct { const char* rel; const char* out; } samples[] = {
        {"items/images-1x/img_bag_coins_platinum.72202ba6.ktx", "decoded_ktx_item.png"},
        {"fight/pause.7903aa46.ktx", "decoded_ktx_pause.png"},
        {"ui/shop.636e0a49.ktx", "decoded_ktx_shop.png"},
        {"locations/arena/arena-2.96073001.ktx", "decoded_ktx_arena2.png"},
        {"fight/callouts.138625b2.ktx", "decoded_ktx_callouts.png"},
    };
    for (const auto& sm : samples) {
        const std::string path = res_root + "/" + sm.rel;
        sf2::data::Texture tex;
        if (!sf2::data::decode_texture(path, tex)) {
            throw std::runtime_error(std::string("cannot decode KTX sample ") + path);
        }
        print_stats(sm.rel, tex);
        save_png(out_dir + "/" + sm.out, tex);
    }
    std::cout << "\n";
}

// --- task 9: independent metadata parser hashes ------------------------------
// Emits an FNV-1a 64-bit hash of EVERY parsed BMFont/atlas field (same byte
// stream implemented independently in harness/asset_parity.py) so the parser
// output can be compared field-for-field for all 145 atlas JSONs and 22 .fnt
// files without dumping huge tables.
namespace {
struct fnv64 {
    std::uint64_t h = 1469598103934665603ULL;
    void byte(std::uint8_t b) { h ^= b; h *= 1099511628211ULL; }
    void u64(std::uint64_t v) {
        for (int i = 0; i < 8; ++i) byte(static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF));
    }
    void str(const std::string& s) {
        u64(s.size());
        for (unsigned char c : s) byte(c);
    }
};

std::uint64_t atlas_hash(const sf2::data::atlas& a) {
    fnv64 f;
    f.u64(static_cast<std::uint64_t>(a.w));
    f.u64(static_cast<std::uint64_t>(a.h));
    f.u64(a.frames.size());
    for (const auto& fr : a.frames) {
        f.str(fr.name);
        f.u64(static_cast<std::uint64_t>(fr.x));
        f.u64(static_cast<std::uint64_t>(fr.y));
        f.u64(static_cast<std::uint64_t>(fr.w));
        f.u64(static_cast<std::uint64_t>(fr.h));
        f.byte(fr.rotated ? 1 : 0);
        f.byte(fr.trimmed ? 1 : 0);
        f.u64(static_cast<std::uint64_t>(fr.source_w));
        f.u64(static_cast<std::uint64_t>(fr.source_h));
        f.u64(static_cast<std::uint64_t>(fr.offset_x));
        f.u64(static_cast<std::uint64_t>(fr.offset_y));
    }
    return f.h;
}

std::uint64_t font_hash(const sf2::data::font& ft) {
    fnv64 f;
    f.u64(static_cast<std::uint64_t>(ft.line_height));
    f.u64(static_cast<std::uint64_t>(ft.base));
    f.u64(static_cast<std::uint64_t>(ft.scale_w));
    f.u64(static_cast<std::uint64_t>(ft.scale_h));
    f.u64(static_cast<std::uint64_t>(ft.size));
    f.str(ft.page);
    f.u64(ft.chars.size());
    for (const auto& c : ft.chars) {
        f.u64(c.id);
        f.u64(static_cast<std::uint64_t>(c.x));
        f.u64(static_cast<std::uint64_t>(c.y));
        f.u64(static_cast<std::uint64_t>(c.w));
        f.u64(static_cast<std::uint64_t>(c.h));
        f.u64(static_cast<std::uint64_t>(c.xoffset));
        f.u64(static_cast<std::uint64_t>(c.yoffset));
        f.u64(static_cast<std::uint64_t>(c.xadvance));
    }
    f.u64(ft.kernings.size());
    for (const auto& k : ft.kernings) {
        f.u64(k.first);
        f.u64(k.second);
        f.u64(static_cast<std::uint64_t>(k.amount));
    }
    return f.h;
}
}  // namespace

void probe_metadata_hashes(const std::string& res_root) {
    std::cout << "=== 9. metadata parser hashes ===\n";
    std::vector<std::pair<std::string, std::string>> atlases;
    std::vector<std::pair<std::string, std::string>> fonts;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(res_root)) {
        if (!entry.is_regular_file()) continue;
        const std::string ext = entry.path().extension().string();
        const std::string rel = std::filesystem::relative(entry.path(), res_root).generic_string();
        if (ext == ".json") {
            try {
                const std::vector<std::uint8_t> b = read_file(entry.path().string());
                const sf2::data::atlas a = sf2::data::atlas_parse(b.data(), b.size());
                char hex[32];
                std::snprintf(hex, sizeof(hex), "%016llx",
                              static_cast<unsigned long long>(atlas_hash(a)));
                atlases.push_back({rel, hex});
            } catch (const std::exception&) {
            }
        } else if (ext == ".fnt") {
            try {
                const std::vector<std::uint8_t> b = read_file(entry.path().string());
                const sf2::data::font ft = sf2::data::font_parse(b.data(), b.size());
                char hex[32];
                std::snprintf(hex, sizeof(hex), "%016llx",
                              static_cast<unsigned long long>(font_hash(ft)));
                fonts.push_back({rel, hex});
            } catch (const std::exception&) {
            }
        }
    }
    std::sort(atlases.begin(), atlases.end());
    std::sort(fonts.begin(), fonts.end());
    for (const auto& a : atlases) std::cout << "[atlas-hash] " << a.first << " " << a.second << "\n";
    for (const auto& f : fonts) std::cout << "[font-hash] " << f.first << " " << f.second << "\n";
    std::cout << "[metadata-hashes] atlases=" << atlases.size()
              << " fonts=" << fonts.size() << "\n\n";
}

} // namespace

int main(int argc, char** argv) {
    // `--decode-file <input> <output.png>`: decode one texture through the
    // shared `decode_texture` dispatch and save RGBA (used by the synthetic
    // DDS BC1/BC2/BC3 and KTX ETC1/ETC2/ETC2a8/a1 parity checks).
    if (argc >= 4 && std::string(argv[1]) == "--decode-file") {
        try {
            sf2::data::Texture tex;
            if (!sf2::data::decode_texture(argv[2], tex)) {
                std::cerr << "texture_probe: decode_texture failed: " << argv[2] << "\n";
                return 1;
            }
            std::cout << "decoded " << argv[2] << ": " << tex.w << "x" << tex.h << "\n";
            save_png(argv[3], tex);
            return 0;
        } catch (const std::exception& e) {
            std::cerr << "texture_probe: error: " << e.what() << "\n";
            return 1;
        }
    }
    const std::string res_root = argc > 1 ? argv[1] : kDefaultRes;
    const std::string out_dir = "reference/extracted/textures";

    try {
        probe_arena(res_root, out_dir);
        probe_fight_ui(res_root, out_dir);
        probe_font(res_root);
        probe_dojo(res_root, out_dir);
        probe_controller(res_root, out_dir);
        probe_ui_frames(res_root, "reference/traces/ui");
        probe_decoder_samples(res_root, out_dir);
        probe_ktx_samples(res_root, out_dir);
        probe_metadata_hashes(res_root);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "texture_probe: error: " << e.what() << "\n";
        return 1;
    }
}
