// App shell implementation — main loop, input, shared asset loading.

#include "app/app.hpp"

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

#include <GLFW/glfw3.h>

#include <cctype>
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <locale>
#include <map>
#include <vector>

#include "app/fight_assets.hpp"
#include "app/quest_engine.hpp"
#include "app/save_system.hpp"
#include "app/debug_overlay.hpp"
#include <chrono>
#include <cstdarg>
#include <cmath>
#include "app/screen_manager.hpp"
#include "app/screens.hpp"
#include "atlas.hpp"
#include "audio/audio.hpp"
#include "font.hpp"
#include "lang_table.hpp"
#include "render/gl.hpp"
#include "scene/magic_effects.hpp"
#include "scene/renderer.hpp"
#include "scene/sprite.hpp"
#include "texture.hpp"
#include "xml_archive.hpp"
#include "xml_doc.hpp"

// JS `b.wheelDelta[1] += a.deltaY | 0` (L78159) + `Lw` (L78231):
// `wheelDelta[0] = wheelDelta[1]; wheelDelta[1] = 0`. GLFW cannot poll the
// wheel, so the scroll callback accumulates here and `poll_input` publishes the
// value for the next `update_fixed`; that step consumes it (`wheel = 0`).
static double g_wheel_accum = 0.0;
#include "zstd_stream.hpp"

namespace sf2::app {

// [probe, authorised] True while `ScreenManager::render` walks the stack, so a
// sound dispatched from a RENDER path can be identified (the Dojo hub's stance
// swishes were being dispatched during its render — see
// `Screen::covers_below`). The definition lives in `core/scene/fight.cpp` so the
// probe binaries that link `sf2_scene` without `sf2_app` still link.

namespace {

// [probe, authorised] One-shot flag set by the `SF2_STALL_MS` stall in
// `update_fixed`; the NEXT presented frame (`App::update`) adds the raw delta,
// so the catch-up is logged there (the in-step line shows the pre-add value).
bool g_clock_stall_pending = false;

std::vector<std::uint8_t> read_file_bytes(const std::string& path) {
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

std::string read_file_text(const std::string& path) {
    const std::vector<std::uint8_t> bytes = read_file_bytes(path);
    return std::string(bytes.begin(), bytes.end());
}

// Decompresses + parses a zstd xml archive (models/animations .dat).
std::vector<sf2::data::archive_entry> load_archive(const std::string& path) {
    const std::vector<std::uint8_t> compressed = read_file_bytes(path);
    const std::vector<std::uint8_t> decompressed =
        sf2::data::zstd_decompress(compressed);
    return sf2::data::xml_archive_parse(decompressed.data(), decompressed.size());
}

const sf2::data::archive_entry* find_entry(
    const std::vector<sf2::data::archive_entry>& entries, const std::string& name) {
    for (const sf2::data::archive_entry& entry : entries) {
        if (entry.name == name) return &entry;
    }
    return nullptr;
}

// The extracted moves.xml / tactic_settings.xml (the game loads them from
// xml.dat; the extracted copies are the canonical source).
std::string extracted_xml(const std::string& name) {
    const std::string path = "reference/extracted/xml/res/" + name;
    if (std::filesystem::exists(path)) {
        return read_file_text(path);
    }
    throw std::runtime_error("extracted xml missing: " + path);
}

// JS `Fa.zcb` (L30154-30159) -> `Mc.F().T1` (L39736-39748). A `<Move
// PackName="X">` is kept in `ra.Lk` (`Fa.Ueb` L30040-30044) only when `T1(X)`
// reports the pack "available". `T1` (L39736-39748):
//   b = hd.F().tm.IQ(a)      — the config_cdn `<packs>` manifest entry for X
//                              (`hd.IS` L47192-47216 keeps only PlatformID="3"
//                              items, groups by Name, the FIRST item per name
//                              wins; `IQ` L47298-47299 is a plain map get);
//   c = find(Mc.wq, name==X) — `Mc.wq` is the PERSISTENT install slot built by
//                              `Mc.IS` (L39710-39729) from `Aa.OJ()`, i.e. the
//                              `<Packs><Pack Name Url ...>` document persisted
//                              under the `SF2Packs` storage key (L102537). It
//                              is NOT built from packs.xml: packs.xml
//                              (`Ja.ki(311)`, L14640+) is only the per-pack
//                              `<DownloadConditions>` config.
//   c == null -> false       (X not installed -> dropped)
//   b != null -> b.url == c.url (installed url must match the CDN url)
//   else      -> true        (installed pack absent from the CDN manifest)
// Packs only ever enter the slot through `Mc.F().dXa(Name, Url, ...)`
// (L39791-39817), and the download flow (`Qn.S` L44708-44719, driven by the
// `<DownloadPack>` quests in quest_extensions/packs.xml) passes the CDN entry
// verbatim: `dXa(Ux.name, Ux.url, ...)`. So for a fully downloaded install
// `T1(X)` <=> X is a config_cdn PlatformID="3" name, with url equality
// satisfied by construction. The port ships every pack's content: model that
// end state exactly — availability = the CDN first-per-name set. In
// particular `_UNUSED_` (in moves.xml, in neither packs.xml nor the CDN
// manifest) stays unavailable, and its 18 moves stay out of the registry.
// The port deliberately does not evaluate packs.xml `<DownloadConditions>`
// (e.g. ZONE_1 = `WinCount(BOSS_LYNX|1) >= 1`): it stands in for the fully
// downloaded game, the state the oracle save seeds.
// Fallback when config_cdn.xml cannot be read: the manifest is empty, so
// `T1` degrades to `c != null` and the packs.xml `<Pack>` names stand in for
// the installed slot (still dropping anything else, e.g. `_UNUSED_`).
std::set<std::string> move_pack_availability() {
    auto parse_doc = [](const std::string& text, sf2::data::xml_doc& doc) {
        doc.parse(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    };
    std::set<std::string> available;  // CDN PlatformID="3" first-per-name set
    try {
        sf2::data::xml_doc cd;
        parse_doc(extracted_xml("config_cdn.xml"), cd);
        // Root element `<data>`; the pack manifest is its `<packs>` child
        // (`Ja.ki(1313).A("packs")`).
        std::set<std::string> seen;
        for (pugi::xml_node it : cd.root().child("data").child("packs").children("item")) {
            const char* pid = it.attribute("PlatformID") ? it.attribute("PlatformID").value() : "";
            if (std::string(pid) != "3") continue;
            const char* n = it.attribute("Name") ? it.attribute("Name").value() : nullptr;
            if (n == nullptr) continue;
            // `hd.IS` (L47206-47213): the FIRST PlatformID="3" node for a
            // name wins (`X.uh` -> `b.set` only when absent).
            if (seen.insert(n).second) available.insert(n);
        }
        return available;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "app: config_cdn.xml pack manifest unreadable (%s); "
                             "falling back to the packs.xml pack names\n", e.what());
    }
    try {
        sf2::data::xml_doc pd;
        parse_doc(extracted_xml("packs.xml"), pd);
        for (pugi::xml_node p : pd.root().child("Packs").children("Pack")) {
            const char* n = p.attribute("Name") ? p.attribute("Name").value() : nullptr;
            if (n != nullptr) available.insert(n);
        }
    } catch (...) {
        // No packs.xml either -> available stays empty -> every PackName drop.
    }
    return available;
}

// Decodes an atlas texture by trying all decodable formats (ktx ASTC, dds BCn, webp, png).
bool decode_atlas_any(const std::string& base, sf2::data::Texture& out) {
    const std::string dir = std::filesystem::path(base).parent_path().string();
    const std::string stem = std::filesystem::path(base).filename().string();
    for (const std::string& ext : {".ktx", ".dds", ".webp", ".png", ".jpg"}) {
        for (const auto& entry : std::filesystem::directory_iterator(dir)) {
            const std::string name = entry.path().filename().string();
            if (name.rfind(stem + ".", 0) == 0 && entry.path().extension().string() == ext) {
                if (sf2::data::decode_texture(entry.path().string(), out)) {
                    return true;
                }
            }
        }
    }
    return false;
}

// Localized asset resolution (JS `G.bg`, L2393-2394): a localized file is
// named `<stem>-<lang>.<hash><ext>`; when it is absent the `<lang=en>` file
// is used (the EN fallback). Returns "" when neither exists.
std::string find_localized_file(const std::string& dir, const std::string& stem,
                                const std::string& lang, const std::string& ext) {
    for (const std::string& l : {lang, std::string("en")}) {
        if (l.empty()) continue;
        const std::string prefix = stem + "-" + l + ".";
        try {
            for (const auto& entry : std::filesystem::directory_iterator(dir)) {
                const std::string name = entry.path().filename().string();
                if (name.rfind(prefix, 0) == 0 && entry.path().extension() == ext) {
                    return entry.path().string();
                }
            }
        } catch (const std::exception&) {
            // missing directory — fall through to the EN attempt
        }
    }
    return {};
}

// JS `G.Ska` (L2392): lowercase the requested language and coerce it to the
// supported set `G.v9` (L2492); anything else (including null) becomes "en".
// Vanilla `assets/localization.xml` (<Languages Default="eng">) agrees.
std::string resolve_language(const std::string& lang) {
    std::string l;
    l.reserve(lang.size());
    for (const char ch : lang) {
        l.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    static const char* const kSupported[] = {"tr", "ru", "pt", "ko", "ja",
                                             "it", "fr", "es", "en", "de"};
    for (const char* const s : kSupported) {
        if (l == s) return l;
    }
    return "en";
}

// JS `Cc.OEa` (off 0x7366e: `(new Ua("^("+iv.join("|")+")$","")).match(a)`) —
// the `iv` regex (off 0x137170 `iv="en de it fr pt ru es tr ja ko".split(" ")`)
// accepts only the ten lowercase tokens.
bool valid_language_token(const std::string& l) {
    static const char* const kSupported[] = {"tr", "ru", "pt", "ko", "ja",
                                             "it", "fr", "es", "en", "de"};
    for (const char* const s : kSupported) {
        if (l == s) return true;
    }
    return false;
}

// The platform UI language's primary subtag (the native analog of the browser
// `navigator.language` the JS platform bridge returns — `Ca.c6a()` =
// `window.GameInterface.getCurrentLanguage()` = `p.get().locale ||
// navigator.language`, microsite-game-interface L61141; `L.web` L33041 reads
// it and validates it against `iv` before `new L(a)`). `std::locale("")`
// reports the user's default locale ("ru-RU"/"Russian_Russia.1251"); take the
// leading 2-letter subtag lowercased. "" when unavailable.
std::string platform_language() {
#ifdef _WIN32
    // The user's default locale (e.g. "ru-RU" -> "ru"). WebView2's
    // `navigator.language` reports the same OS UI language.
    wchar_t buf[LOCALE_NAME_MAX_LENGTH] = {};
    const int n = GetUserDefaultLocaleName(buf, LOCALE_NAME_MAX_LENGTH);
    if (n > 1) {
        std::string l;
        for (int i = 0; i < n - 1 && l.size() < 2; ++i) {
            const wchar_t c = buf[i];
            if (c < 0x80 && std::isalpha(static_cast<unsigned char>(c))) {
                l.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
            } else {
                break;
            }
        }
        if (!l.empty()) return l;
    }
#endif
    try {
        const std::string name = std::locale("").name();
        std::string l;
        for (const char ch : name) {
            if (!std::isalpha(static_cast<unsigned char>(ch))) break;
            l.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
            if (l.size() == 2) break;
        }
        return l;
    } catch (const std::exception&) {
        return {};
    }
}

// JS `Tk.n5` (L88) verbatim: the localized "Loading" word (UTF-8 bytes).
const char* loading_word(const std::string& lang) {
    if (lang == "de") return "Laden";
    if (lang == "es") return "Cargando";
    if (lang == "fr") return "Chargement";
    if (lang == "it") return "Caricamento";
    if (lang == "ja") return "\xE8\xAA\xAD\xE3\x81\xBF\xE8\xBE\xBC\xE3\x81\xBF\xE4\xB8\xAD";
    if (lang == "ko") return "\xEB\xA1\x9C\xEB\x94\xA9 \xEC\xA4\x91";
    if (lang == "pt") return "Carregando";
    if (lang == "ru") return "\xD0\x97\xD0\xB0\xD0\xB3\xD1\x80\xD1\x83\xD0\xB7\xD0\xBA\xD0\xB0";
    if (lang == "tr") return "Y\xC3\xBCkleniyor";
    return "Loading";
}

// Helper to load a TexturePacker atlas (json + sibling texture) under dir/prefix.
static GLuint load_ui_atlas_bundle_impl(sf2::app::App& app, const std::string& dir, const std::string& prefix) {
    std::string json_path;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind(prefix + ".", 0) == 0 && entry.path().extension().string() == ".json") {
            json_path = entry.path().string();
            break;
        }
    }
    if (json_path.empty()) return 0;
    sf2::data::Texture tex;
    if (!decode_atlas_any(dir + "/" + prefix, tex)) {
        std::fprintf(stderr, "app: atlas texture missing for %s/%s\n", dir.c_str(), prefix.c_str());
        return 0;
    }
    const GLuint gl = app.renderer().texture_for(prefix + "_atlas", tex);
    if (gl == 0) return 0;
    try {
        const std::vector<std::uint8_t> jb = read_file_bytes(json_path);
        const sf2::data::atlas a = sf2::data::atlas_parse(jb.data(), jb.size());
        for (const auto& fr : a.frames) {
            app.register_atlas_frame(fr, a.w, a.h, gl);
        }
        std::fprintf(stdout, "[app] atlas %s/%s: %dx%d tex %dx%d %zu frames (tex %u)\n",
                     dir.c_str(), prefix.c_str(), a.w, a.h, tex.w, tex.h, a.frames.size(), gl);
        return gl;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "app: atlas parse failed %s: %s\n", json_path.c_str(), e.what());
        return 0;
    }
}

// The magic effect atlases: `res/magic_ktx.72456186.dat` is a zstd-packed
// xml-archive (158 entries = 79 `res/magic/mgc_*.json` + 79 sibling `.ktx`).
// Each json is a TexturePacker atlas (JS `pi.VJa`, L1703) whose frame run is
// the `magic/<Sequence>` descriptor's `ni` source (`cv.lwb` L839). The frames
// are registered for drawing (the app atlas cache, keyed by frame name) and
// the Sequence stem -> frame-name run is handed to `sf2::scene` for the
// descriptor build (`set_magic_atlas_frames`).
void load_magic_atlas_bundle(sf2::app::App& app, const std::string& res) {
    try {
        const std::vector<sf2::data::archive_entry> ar =
            load_archive(res + "/magic_ktx.72456186.dat");
        std::map<std::string, const sf2::data::archive_entry*> ktx;
        for (const auto& e : ar) {
            if (e.name.size() > 4 &&
                e.name.compare(e.name.size() - 4, 4, ".ktx") == 0) {
                ktx.emplace(e.name, &e);
            }
        }
        std::map<std::string, std::vector<std::string>> atlas_frames;
        std::size_t atlases = 0, frames = 0, textured = 0;
        for (const auto& e : ar) {
            if (e.name.size() <= 5 ||
                e.name.compare(e.name.size() - 5, 5, ".json") != 0) {
                continue;
            }
            const std::string stem = e.name.substr(0, e.name.size() - 5);
            const std::string leaf = stem.substr(stem.find_last_of('/') + 1);
            const sf2::data::atlas a =
                sf2::data::atlas_parse(e.data.data(), e.data.size());
            // Texture: the sibling `.ktx` archive entry, decoded in memory.
            unsigned int gl = 0;
            const auto kt = ktx.find(stem + ".ktx");
            if (kt != ktx.end()) {
                sf2::data::Texture tex;
                if (sf2::data::decode_texture_bytes(kt->second->data.data(),
                                                    kt->second->data.size(),
                                                    ".ktx", tex)) {
                    gl = app.renderer().texture_for(leaf + "_atlas", tex);
                }
            }
            if (gl != 0) {
                for (const auto& fr : a.frames) {
                    app.register_atlas_frame(fr, a.w, a.h, gl);
                }
                ++textured;
            }
            std::vector<std::string> names;
            names.reserve(a.frames.size());
            for (const auto& fr : a.frames) names.push_back(fr.name);
            frames += names.size();
            atlas_frames[leaf] = std::move(names);
            ++atlases;
        }
        sf2::scene::set_magic_atlas_frames(std::move(atlas_frames));
        std::fprintf(stdout,
                     "[app] magic atlases: %zu json (%zu textured, %zu frames) "
                     "from magic_ktx.72456186.dat\n",
                     atlases, textured, frames);
        std::fflush(stdout);
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "app: magic atlas load failed: %s\n", ex.what());
    }
}

} // namespace

// JS `P.CFa` (L621-622) + `T4a` (L218472) + `Si.cxb`/`Si.dxb` (L653-655).
// Builds the per-fight tactics set the JS registers for the two fighters'
// weapon subtypes: the singles `tactics/<w>.dat` (w=="" -> `default.dat`) and
// the canonical pairs `tactics/<g>_<f>.dat` (`Si.adb`: g==f || g=="" ||
// (f!="" && g<f)), skipping the self-pair `(g,g)` when g is a fighter weapon
// (`b` after `J.remove(b, Au="Fists")`). Missing files are skipped (JS
// `G.data.v[...] == null` -> null). Previously app.cpp hard-loaded only
// `fists_fists.dat`, so every non-Fists enemy resolved no table record.
std::vector<sf2::scene::TacticsFile> FightAssets::select_tactics(
    const std::string& my_weapon, const std::string& enemy_weapon) const {
    std::vector<sf2::scene::TacticsFile> out;
    if (tactics_dir.empty()) return out;
    // `FightController::setup` maps an empty enemy subtype to "Fists"; mirror
    // that here so the two agree.
    const std::string enemy =
        enemy_weapon.empty() ? std::string("Fists") : enemy_weapon;

    auto lower = [](std::string s) {
        for (char& c : s) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        return s;
    };
    auto contains = [](const std::vector<std::string>& v, const std::string& s) {
        return std::find(v.begin(), v.end(), s) != v.end();
    };
    auto dedup_push = [&](std::vector<std::string>& v, const std::string& s) {
        if (!contains(v, s)) v.push_back(s);
    };

    // a = [my, enemy, "Fists"(Au), ""]; b = [my, enemy] minus Au.
    std::vector<std::string> a;
    dedup_push(a, my_weapon);
    dedup_push(a, enemy);
    dedup_push(a, "Fists");
    dedup_push(a, "");
    std::vector<std::string> b;
    dedup_push(b, my_weapon);
    dedup_push(b, enemy);
    b.erase(std::remove(b.begin(), b.end(), std::string("Fists")), b.end());

    // `Si.adb(g,f)`: the pair loads only in canonical order.
    auto adb = [](const std::string& g, const std::string& f) {
        return g == f || g.empty() || (!f.empty() && g < f);
    };

    // The directory index (stem -> path), so `<stem>.<hash>.dat` resolves.
    std::map<std::string, std::string> by_stem;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(tactics_dir, ec)) {
        if (!e.is_regular_file()) continue;
        const std::string name = e.path().filename().string();
        const std::size_t dot = name.find('.');
        if (dot == std::string::npos) continue;
        if (name.substr(name.size() - 4) != ".dat") continue;
        by_stem.emplace(name.substr(0, dot), e.path().string());
    }

    auto load_one = [&](const std::string& stem, bool pair) {
        const auto it = by_stem.find(stem);
        if (it == by_stem.end()) return;  // JS `G.data.v` miss -> null
        try {
            const std::vector<std::uint8_t> bytes = read_file_bytes(it->second);
            std::vector<sf2::scene::TacticsFile> parsed =
                sf2::scene::tactics_parse_file(bytes.data(), bytes.size(), pair);
            for (sf2::scene::TacticsFile& tf : parsed) {
                out.push_back(std::move(tf));
            }
        } catch (const std::exception&) {
            // Malformed/short file: JS would leave the table untouched.
        }
    };

    // Singles (`Si.cxb` L653: one cstring per record).
    for (const std::string& g : a) {
        load_one(g.empty() ? std::string("default") : lower(g), /*pair=*/false);
    }
    // Pairs (`Si.dxb` L654-655: two cstrings per record).
    for (const std::string& g : a) {
        for (const std::string& f : a) {
            if (g == f && contains(b, g)) continue;  // JS self-pair skip
            if (!adb(g, f)) continue;
            load_one(lower(g) + "_" + lower(f), /*pair=*/true);
        }
    }
    std::fprintf(stdout, "[tactics] select my=%s enemy=%s -> %zu sets\n",
                 my_weapon.c_str(), enemy.c_str(), out.size());
    std::fflush(stdout);
    return out;
}

App::App() = default;

App::~App() { shutdown(); }

// Menu font (BMFont binary + png page): JS asset ids 264/265
// (`ui/font{lang}.{png,fnt}`, `G.rq` L1281033). Factored out of `init` so
// `reload_language` (the `L.K.reload()` analogue) can re-run it after
// `G.Ska`. Never throws; `menu_font_` stays null on failure.
void App::load_menu_font_() {
    menu_font_.reset();
    font_tex_ = 0;
    try {
        const std::string ui = res_root_ + "/ui";
        menu_font_ = std::make_unique<sf2::data::font>();
        const std::string fnt_path = find_localized_file(ui, "font", lang_, ".fnt");
        if (fnt_path.empty()) {
            throw std::runtime_error("no ui/font-*.fnt");
        }
        {
            const std::vector<std::uint8_t> fnt_bytes = read_file_bytes(fnt_path);
            *menu_font_ = sf2::data::font_parse(fnt_bytes.data(), fnt_bytes.size());
        }
        sf2::data::Texture font_tex;
        std::string page_lang;
        if (decode_atlas_any(ui + "/font-" + lang_, font_tex)) {
            page_lang = lang_;
        } else if (lang_ != "en" && decode_atlas_any(ui + "/font-en", font_tex)) {
            page_lang = "en";
            std::fprintf(stdout, "[app] font page fallback -> en\n");
        } else {
            std::fprintf(stderr, "app: font page png unavailable\n");
        }
        if (!page_lang.empty()) {
            // Upload under a lang-unique key (so a language change gets a
            // FRESH page — `texture_for` caches by name), then alias the
            // stable "font-en" key the sprite layer resolves.
            const GLuint gl = renderer_->texture_for("font-page:" + page_lang, font_tex);
            if (gl != 0) {
                font_tex_ = gl;
                renderer_->texture_alias("font-en", gl);
            }
        }
        std::fprintf(stdout, "[app] menu font[%s]: %zu chars %dx%d tex %u (%s)\n",
                     lang_.c_str(), menu_font_->chars.size(), menu_font_->scale_w,
                     menu_font_->scale_h, font_tex_, fnt_path.c_str());
        std::fflush(stdout);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "app: font load failed: %s\n", e.what());
        menu_font_.reset();
    }
}

// The per-language SETTINGS-dialog font (`un.C8`, JS L1917 at offset
// 993155): `ui/settings_font.dat` (asset 253) is a zstd container holding
// one BMFont per `iv` entry ("en de it fr pt ru es tr ja ko", L1274223);
// `ui/settings_font.png` (asset 252) is their shared page. Never throws.
void App::load_settings_fonts_() {
    settings_fonts_loaded_ = true;
    try {
        const std::string ui = res_root_ + "/ui";
        std::string dat;
        for (const auto& entry : std::filesystem::directory_iterator(ui)) {
            const std::string name = entry.path().filename().string();
            if (name.rfind("settings_font.", 0) == 0 &&
                entry.path().extension().string() == ".dat") {
                dat = entry.path().string();
                break;
            }
        }
        if (dat.empty()) {
            std::fprintf(stderr, "app: settings_font.dat unavailable\n");
            return;
        }
        const std::vector<std::uint8_t> comp = read_file_bytes(dat);
        const std::vector<std::uint8_t> raw = sf2::data::zstd_decompress(comp);
        // JS `un` ctor: `var d=G.Oq(253); ... for(var e=0,f=iv;e<f.length;)
        // { let q=f[e++]; var g=d.ie(),h=new kb(new ArrayBuffer(g));
        // d.ek(h,0,g); ... }` — read a u16 length then that many BMFont bytes,
        // one per `iv` entry, in `iv` order.
        static const char* const kIv[] = {"en", "de", "it", "fr", "pt",
                                          "ru", "es", "tr", "ja", "ko"};
        std::size_t off = 0;
        std::size_t parsed = 0;
        for (const char* lang : kIv) {
            if (off + 2 > raw.size()) break;
            const std::size_t n = static_cast<std::size_t>(raw[off]) |
                                  (static_cast<std::size_t>(raw[off + 1]) << 8);
            off += 2;
            if (n == 0 || off + n > raw.size()) break;
            settings_fonts_[lang] = sf2::data::font_parse(raw.data() + off, n);
            const sf2::data::font& f = settings_fonts_[lang];
            std::fprintf(stdout,
                         "[settings] settings_font[%s]: %zu chars %dx%d lh=%d base=%d "
                         "size=%d page='%s'\n",
                         lang, f.chars.size(), f.scale_w, f.scale_h, f.line_height, f.base,
                         f.size, f.page.c_str());
            off += n;
            ++parsed;
        }
        sf2::data::Texture tex;
        if (decode_atlas_any(ui + "/settings_font", tex)) {
            settings_font_tex_ = renderer_->texture_for("settings_font", tex);
        } else {
            std::fprintf(stderr, "app: settings_font.png unavailable\n");
        }
        std::fprintf(stdout, "[settings] settings font atlas: %zu langs tex %u (%s)\n",
                     parsed, settings_font_tex_, dat.c_str());
        std::fflush(stdout);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "app: settings font load failed: %s\n", e.what());
    }
}

// JS boot reader (off 0x7d0b): `var b=Aa.load().st().attributes.get(
// "Language"); b=b!=null?b:""; b!=""&&Cc.OEa(b)&&G.Ska(b);` — the persisted
// `<CurrentUser Language>` (validated against `iv`) overrides the platform
// locale. An explicit CLI `cli_lang` wins. `Aa.load()` uses the template when
// no save exists, which carries no `Language` -> platform.
std::string App::resolve_boot_language(const std::string& platform_lang,
                                       const std::string& cli_lang,
                                       const std::string& save_path) {
    if (!cli_lang.empty()) return resolve_language(cli_lang);
    try {
        SaveSystem ss(save_path, std::string());
        const std::string saved = ss.save_language();
        if (!saved.empty() && valid_language_token(saved)) return saved;
    } catch (const std::exception&) {
    }
    return resolve_language(platform_lang);
}

// JS `L.K.reload()` (offset 27162: `a?window.location=window.location.pathname
// :window.location.reload(!0)`) — a full browser page reload, which has NO
// exact desktop analogue. The closest JS-exact state reset: `G.Ska(lang)`
// (L1230347) then re-run the language-dependent asset loads and land back on
// the boot hub. `settings_run_row` kRestart calls this.
bool App::reload_language(const std::string& lang) {
    lang_ = resolve_language(lang);
    ++reload_count_;
    std::fprintf(stdout, "[app] L.K.reload(): G.Ska('%s') -> reload #%d\n", lang_.c_str(),
                 reload_count_);
    std::fflush(stdout);
    // JS `un.rHa` case 5 (off 0x995553): `this.t9&&(G.Ska(this.$u),
    // p.TJ.save(!0)),L.K.reload()` — the language is committed to the save
    // BEFORE the reload, so a fresh process boots into it.
    if (save_) {
        try {
            WarriorSave w = save_->load();
            w.language = lang_;
            save_->save(w);
            // JS `oF`: `G.Rq()!="en" ? set : removeAttribute` — mirror the
            // log to the actual attribute state.
            if (lang_ == "en") {
                std::fprintf(stdout, "[app] language persisted: Language removed (en)\n");
            } else {
                std::fprintf(stdout, "[app] language persisted: Language=\"%s\"\n",
                             lang_.c_str());
            }
            std::fflush(stdout);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[app] language persist failed: %s\n", e.what());
        }
    }
    load_menu_font_();
    settings_fonts_.clear();
    settings_font_tex_ = 0;
    settings_fonts_loaded_ = false;
    load_settings_fonts_();  // string table reloads via `ensure_lang`'s lang key
    if (screens_) {
        screens_->clear();
        // JS `L.K.reload()` is a FULL page reload: the reloaded `ha` quest hub,
        // the `p.o.AG` session map and every scene-scoped UI-guidance signal
        // start EMPTY. Clear the engine's session state so a dialog/quest
        // queued before the reload cannot resurface over the fresh boot (the
        // reported "after the reload the sensei said go to the shop but the
        // Lynx dialog opened").
        quest_engine().reset_session_for_reload();
        screens_->push(make_screen(*screens_, kScreenDojo));
    }
    return !settings_fonts_.empty();
}

bool App::init(const std::string& res_root, const std::string& save_path,
               const std::string& lang, bool hidden, bool boot_timeline) {
    res_root_ = res_root;
    save_path_ = save_path;
    // JS `G.Ska` (L2392): lowercase + default/coerce to "en" (the supported
    // set is `G.v9`, L2492). The runtime lang source is the boot reader (off
    // 0x7d0b: the persisted `<CurrentUser Language>`, else the platform
    // locale — JS `Ca.c6a()`, see platform_language) unless the caller passed
    // one explicitly.
    const std::string platform = platform_language();
    lang_ = resolve_boot_language(platform, lang, save_path);
    std::fprintf(stdout, "[app] language: platform='%s' requested='%s' -> '%s'\n",
                 platform.c_str(), lang.c_str(), lang_.c_str());
    std::fflush(stdout);

    renderer_ = std::make_unique<sf2::render::Renderer>();
    GLFWwindow* window = nullptr;
    if (!renderer_->init(view_w_, view_h_, /*hidden=*/hidden, &window)) {
        std::fprintf(stderr, "app: renderer init failed\n");
        return false;
    }
    // Keyboard is read by polling `glfwGetKey`, which only reflects keys the
    // focused window received (GLFW `Ik` equivalent: the browser canvas holds
    // focus while playing). A window launched under a terminal can open
    // inactive, so request focus explicitly; otherwise no key reaches
    // `poll_input` until the user clicks.
    // RULE 0: a hidden (driver/tour/probe) window must NEVER be foregrounded.
    if (window != nullptr && !hidden) {
        glfwFocusWindow(window);
    }
    // The wheel is the one button-less input GLFW cannot poll: accumulate
    // `deltaY` per notch (the JS `wheel` listener, L78159). Registered for the
    // hidden driver windows too — the probes inject through `inject_wheel`.
    if (window != nullptr) {
        glfwSetScrollCallback(window, [](GLFWwindow*, double, double yoffset) {
            g_wheel_accum += static_cast<double>(static_cast<int>(yoffset));
        });
    }

    // Save system — first run uses the users_default template. The shipped
    // res has the hashed name users_default.b7da2019.xml (G.rq[9]); the
    // extracted copy lives at reference/extracted/xml/res/users_default.xml.
    std::string default_save = res_root + "/users_default.xml";
    if (!std::filesystem::exists(default_save)) {
        const std::string hashed = res_root + "/users_default.b7da2019.xml";
        if (std::filesystem::exists(hashed)) {
            default_save = hashed;
        } else {
            const std::string extracted = "reference/extracted/xml/res/users_default.xml";
            if (std::filesystem::exists(extracted)) {
                default_save = extracted;
            }
        }
    }
    try {
        save_ = std::make_unique<SaveSystem>(save_path, default_save);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "app: save init failed: %s\n", e.what());
        return false;
    }
    // JS `sc` ctor (L6741-6754): the save's `<Sounds><Sound|Music Mute>` are
    // applied when the save is PARSED — at boot, before any screen or music
    // exists (`ta.WT`/`ta.VT` = the SFX/MUSIC bus). The port only applied them
    // inside `open_settings_dialog`, so a muted save booted AUDIBLE (and the
    // hub's menu track played unmuted) until Settings was opened once.
    try {
        const sf2::app::WarriorSave w = save_->load();
        sf2::audio::AudioEngine& au = sf2::audio::AudioEngine::instance();
        if (au.sfx_muted() != w.sound_muted) au.set_sfx_muted(w.sound_muted);
        if (au.music_muted() != w.music_muted) au.set_music_muted(w.music_muted);
        std::fprintf(stdout, "[audio] boot mutes: sound=%d music=%d (save)\n",
                     w.sound_muted ? 1 : 0, w.music_muted ? 1 : 0);
        std::fflush(stdout);
    } catch (const std::exception&) {
    }

    // Dojo background (webp + atlas json) — the menu/map backdrop.
    try {
        const std::string loc = res_root + "/locations/dojo";
        sf2::data::Texture tex;
        if (decode_atlas_any(loc + "/dojo", tex)) {
            const GLuint gl_tex = renderer_->texture_for("dojo_bg", tex);
            const std::vector<std::uint8_t> json_bytes =
                read_file_bytes(loc + "/dojo.d31b1e71.json");
            const sf2::data::atlas a = sf2::data::atlas_parse(json_bytes.data(), json_bytes.size());
            for (const auto& fr : a.frames) {
                renderer_->texture_alias(fr.name, gl_tex);
            }
            // The full-screen background frame (_0015_bg: 1936x512 in a
            // 1960-wide arena). Draw it scaled to the view.
            dojo_sprite_ = std::make_unique<sf2::scene::Sprite>();
            dojo_sprite_->texture_name = "_0015_bg";
            dojo_sprite_->solid = false;
            const auto* frame = [&]() -> const sf2::data::atlas_frame* {
                for (const auto& fr : a.frames) {
                    if (fr.name == "_0015_bg") return &fr;
                }
                return nullptr;
            }();
            if (frame != nullptr) {
                dojo_sprite_->frame_x = static_cast<float>(frame->x);
                dojo_sprite_->frame_y = static_cast<float>(frame->y);
                dojo_sprite_->frame_w = static_cast<float>(frame->w);
                dojo_sprite_->frame_h = static_cast<float>(frame->h);
                dojo_sprite_->tex_w = static_cast<float>(a.w);
                dojo_sprite_->tex_h = static_cast<float>(a.h);
                // Center the bg on the view, stretched to cover it.
                dojo_sprite_->transform.set_pos(view_w_ / 2.0f, view_h_ / 2.0f);
                dojo_sprite_->transform.set_scale(static_cast<float>(view_w_) / frame->w,
                                                  static_cast<float>(view_h_) / frame->h);
            }
        } else {
            std::fprintf(stderr, "app: dojo webp unavailable — flat bg\n");
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "app: dojo bg load failed: %s\n", e.what());
    }

    // Menu font (BMFont binary + png page): JS asset ids 264/265,
    // `ui/font{lang}.{png,fnt}` (PORT_AUDIT_UI §0.3 — the RU BMF ships).
    // Missing localized files fall back to EN (JS `G.bg` L2394).
    load_menu_font_();

    // The per-language SETTINGS-dialog font map (`un.C8`): built lazily when
    // the settings dialog opens, matching the JS `B()`/constructor pair
    // (`E.eD(252); G.Qr(253)` + `new un`). Preloaded here only when the shell
    // is not headless-lite; the dialog itself calls `load_settings_fonts_()`.
    // (Left to the dialog to avoid decoding zstd for every boot.)

    // Splash/Loader art (JS `Rg` L1967 / `ad` L1969; asset ids 274-279):
    // `splash/loading{lang}.{png,fnt}` (276/277), `splash/logo.png` (275),
    // `splash/bg.jpg` (279). Crash-safe: a miss leaves the overlay art
    // null/0 and the boot proceeds (PORT_AUDIT_UI §4.12).
    try {
        const std::string splash = res_root + "/splash";
        const std::string lf = find_localized_file(splash, "loading", lang_, ".fnt");
        if (!lf.empty()) {
            const std::vector<std::uint8_t> b = read_file_bytes(lf);
            splash_loading_font_ =
                std::make_unique<sf2::data::font>(sf2::data::font_parse(b.data(), b.size()));
            sf2::data::Texture ltex;
            if (decode_atlas_any(splash + "/loading-" + lang_, ltex) ||
                (lang_ != "en" && decode_atlas_any(splash + "/loading-en", ltex))) {
                splash_loading_tex_ = renderer_->texture_for("splash_loading", ltex);
            }
        }
        sf2::data::Texture logo;
        if (decode_atlas_any(splash + "/logo", logo)) {
            splash_logo_tex_ = renderer_->texture_for("splash_logo", logo);
            splash_logo_w_ = logo.w;
            splash_logo_h_ = logo.h;
        }
        sf2::data::Texture bg;
        if (decode_atlas_any(splash + "/bg", bg)) {
            splash_bg_tex_ = renderer_->texture_for("splash_bg", bg);
            splash_bg_w_ = bg.w;
            splash_bg_h_ = bg.h;
        }
        // `Tk.mG` = E.get(278) (cast) and `Tk.qe` = E.get(274) (scroll):
        // standalone splash art (cast.* / scroll.*, webp/avif), decoded
        // directly like the sensei portrait below. `E.get(279)` is the
        // full-screen fill (bg.jpg) `gG`, already loaded as "splash_bg".
        const auto load_splash_art = [&](const char* prefix, const char* alias,
                                         unsigned int* out_tex, int* out_w, int* out_h) {
            for (const auto& entry : std::filesystem::directory_iterator(splash)) {
                const std::string name = entry.path().filename().string();
                if (name.rfind(prefix, 0) != 0) continue;
                const std::string ext = entry.path().extension().string();
                if (ext != ".webp" && ext != ".png" && ext != ".avif") continue;
                sf2::data::Texture tex;
                if (!sf2::data::decode_texture(entry.path().string(), tex)) continue;
                *out_tex = renderer_->texture_for(alias, tex);
                *out_w = tex.w;
                *out_h = tex.h;
                break;
            }
        };
        load_splash_art("cast.", "splash_cast", &splash_cast_tex_, &splash_cast_w_,
                        &splash_cast_h_);
        load_splash_art("scroll.", "splash_scroll", &splash_scroll_tex_, &splash_scroll_w_,
                        &splash_scroll_h_);
        // Loader screen (`ad` view `tr`, L1867-1868): `loader/logo.png` (816,
        // `tr.pE`) + `loader/bg.jpg` (817, `ef.Qa`). Separate assets from the
        // Preloader `Tk` art above; a miss leaves them 0 and the loader falls
        // back to the text-only overlay.
        {
            const std::string loader_dir = res_root + "/loader";
            sf2::data::Texture llogo;
            if (decode_atlas_any(loader_dir + "/logo", llogo)) {
                loader_logo_tex_ = renderer_->texture_for("loader_logo", llogo);
                loader_logo_w_ = llogo.w;
                loader_logo_h_ = llogo.h;
            }
            sf2::data::Texture lbg;
            if (decode_atlas_any(loader_dir + "/bg", lbg)) {
                loader_bg_tex_ = renderer_->texture_for("loader_bg", lbg);
                loader_bg_w_ = lbg.w;
                loader_bg_h_ = lbg.h;
            }
            std::fprintf(stdout, "[app] loader art: logo %dx%d tex %u, bg %dx%d tex %u\n",
                         loader_logo_w_, loader_logo_h_, loader_logo_tex_, loader_bg_w_,
                         loader_bg_h_, loader_bg_tex_);
        }
        std::fprintf(stdout,
                     "[app] splash: loading font %zu chars tex %u, logo tex %u, bg tex %u, "
                     "cast tex %u, scroll tex %u\n",
                     splash_loading_font_ != nullptr ? splash_loading_font_->chars.size() : 0,
                     splash_loading_tex_, splash_logo_tex_, splash_bg_tex_, splash_cast_tex_,
                     splash_scroll_tex_);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "app: splash load failed: %s\n", e.what());
    }

    // Fight HUD fonts: digits (timer) + round (round label). The .fnt page
    // name is e.g. "digits_0.png" — the real file is digits.<hash>.png.
    try {
        const std::string fight = res_root + "/fight";
        for (const auto& entry : std::filesystem::directory_iterator(fight)) {
            const std::string name = entry.path().filename().string();
            if (name.rfind("digits.", 0) == 0 && entry.path().extension() == ".fnt") {
                const std::vector<std::uint8_t> b = read_file_bytes(entry.path().string());
                digits_font_ = std::make_unique<sf2::data::font>(sf2::data::font_parse(b.data(), b.size()));
                sf2::data::Texture tex;
                if (decode_atlas_any(fight + "/digits", tex)) {
                    digits_tex_ = renderer_->texture_for("digits_font", tex);
                    std::fprintf(stdout, "[app] digits font: %zu chars %dx%d tex %u (%s)\n",
                                 digits_font_->chars.size(), digits_font_->scale_w,
                                 digits_font_->scale_h, digits_tex_, name.c_str());
                }
                break;
            }
        }
        for (const auto& entry : std::filesystem::directory_iterator(fight)) {
            const std::string name = entry.path().filename().string();
            if (name.rfind("round.", 0) == 0 && entry.path().extension() == ".fnt") {
                const std::vector<std::uint8_t> b = read_file_bytes(entry.path().string());
                round_font_ = std::make_unique<sf2::data::font>(sf2::data::font_parse(b.data(), b.size()));
                sf2::data::Texture tex;
                if (decode_atlas_any(fight + "/round", tex)) {
                    round_tex_ = renderer_->texture_for("round_font", tex);
                    std::fprintf(stdout, "[app] round font: %zu chars %dx%d tex %u (%s)\n",
                                 round_font_->chars.size(), round_font_->scale_w,
                                 round_font_->scale_h, round_tex_, name.c_str());
                }
                break;
            }
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "app: fight font load failed: %s\n", e.what());
    }

    // UI atlases (menu/map/shop/profile/etc.) — KTX ASTC decoded to RGBA.
    try {
        const std::string ui = res_root + "/ui";
        const std::string mp = res_root + "/map";
        load_ui_atlas_bundle_impl(*this, ui, "menu");
        load_ui_atlas_bundle_impl(*this, ui, "shop");
        load_ui_atlas_bundle_impl(*this, ui, "profile");
        load_ui_atlas_bundle_impl(*this, ui, "misc");
        load_ui_atlas_bundle_impl(*this, ui, "skills");
        // Enchantment icons (JS `E.get(266)` = the `enchantments` atlas): the
        // shop cell `SE` icon row (`ns.j5` L2308) + the item detail enchant
        // list resolve their frames here (`EnchantmentBleeding`, ...).
        load_ui_atlas_bundle_impl(*this, ui, "enchantments");
        load_ui_atlas_bundle_impl(*this, mp, "buttons");
        // Map battle previews (JS Rr.ZL L87490-87495: Wu.qg(E.get(cz(a))) +
        // Wu.Cb(a) -> the frame preview_bosses/<boss> / preview_main/<zone>
        // / preview_pvp/<..>, 400x200 frames of an 800x1400 page).
        load_ui_atlas_bundle_impl(*this, mp, "preview_bosses");
        load_ui_atlas_bundle_impl(*this, mp, "preview_main");
        load_ui_atlas_bundle_impl(*this, mp, "preview_pvp");
        // Virtual-gamepad art (Joystick*, btn_punch_*, btn_kick_*): loaded
        // at boot (Dojo wave) so the Dojo hub pad resolves on frame 1.
        // Before, only the FightScreen ctor loaded it, so the hub pad was
        // a silent miss until a fight had run ([ui] miss telemetry).
        load_ui_atlas_bundle_impl(*this, ui, "controller");
        // Fight HUD atlas (HealthBar_*, Round_*, FightPause) — 1px slices
        // stretched to the bar rects (see screens.cpp FightScreen HUD).
        load_ui_atlas_bundle_impl(*this, res_root + "/fight", "ui");
    } catch (const std::exception& e) {
        std::fprintf(stderr, "app: ui atlas load failed: %s\n", e.what());
    }

    // Sensei portrait (Dojo wave): quest dialogs pass
    // Image="character_sensei_small" (JS `He` L1045-1048); the 256px webp
    // ships with transparent corners already (no CPU masking needed).
    // The green ring is dialog chrome drawn by the Dojo screen.
    try {
        const std::string dir = res_root + "/users/images";
        for (const auto& entry : std::filesystem::directory_iterator(dir)) {
            const std::string name = entry.path().filename().string();
            if (name.rfind("character_sensei_small.", 0) != 0) continue;
            const std::string ext = entry.path().extension().string();
            if (ext != ".webp" && ext != ".png") continue;
            sf2::data::Texture tex;
            if (!sf2::data::decode_texture(entry.path().string(), tex)) continue;
            const GLuint gl = renderer_->texture_for("sensei_portrait", tex);
            std::fprintf(stdout, "[app] sensei portrait: %s %dx%d (tex %u)\n",
                         name.c_str(), tex.w, tex.h, gl);
            std::fflush(stdout);
            break;
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "app: sensei portrait load failed: %s\n", e.what());
    }

    screens_ = std::make_unique<ScreenManager>(*this);

    // The shared fight assets (models/moves/clips/tactics/location). Built
    // once; the Shop/Equipment screens rebuild the merged model on equip.
    try {
        fight_assets_ = std::make_unique<FightAssets>();
        // JS `v.wya` (`internal_settings.xml` `<PivotNode Name>`, parse L1155,
        // default "NPivot"): the bone every fighter is anchored on
        // (`Dl.jX`/`Dl.Trb`/`Dl.oL` L577). Wire the shipped value into the
        // scene anchor before any Fighter samples (dojo figures are created
        // lazily on first render, the fight later).
        try {
            const std::string settings_xml = extracted_xml("internal_settings.xml");
            sf2::data::xml_doc doc;
            doc.parse(reinterpret_cast<const std::uint8_t*>(settings_xml.data()),
                      settings_xml.size());
            const pugi::xml_node root = doc.root().first_child();
            if (root) {
                const pugi::xml_node pivot = root.child("PivotNode");
                if (pivot && pivot.attribute("Name")) {
                    sf2::scene::set_fighter_pivot_bone(pivot.attribute("Name").value());
                }
            }
            // JS `v` statics (parse L1154-1158): AlignTargetAttributes
            // (`v.wv`), BlockDefense (`v.pYa`), SlowMotion (`v.lNa`),
            // DamageDoublingRange (`v.BP`), DamageFactor/BlockDamageFactor/
            // CriticalHit rows, Lifesteal (`v.kha`), Shock (`v.Ub`), Magic
            // (`v.jA`). Loaded from the SAME document.
            sf2::scene::load_fight_params_from_settings(settings_xml);
            // `v.eo.parse(a.A("Attributes"))` @591524 + `v.Ova.parse(
            // a.A("BarScales"))` @593981: the shop attribute/bar-scale tables
            // parsed from the SAME document (replaces the transcribed tables).
            sf2::app::load_shop_tables_from_settings(settings_xml);
            // `ye.parse` (L467424): forge.xml `<Forge><AspectScale>` -> the
            // `gea(level)` table the perk `<Set>` evaluator reads.
            sf2::scene::load_aspect_scale_from_forge(extracted_xml("forge.xml"));
        } catch (const std::exception&) {
            // Config absent: keep the shipped default "NPivot".
        }
        const std::string res = res_root_;
        const std::vector<sf2::data::archive_entry> models =
            load_archive(res + "/models.473fd74f.dat");
        const auto load_model = [&](const std::string& name) {
            const sf2::data::archive_entry* e = find_entry(models, name);
            if (e == nullptr) throw std::runtime_error("model '" + name + "' not found");
            return sf2::scene::model_parse(e->data.data(), e->data.size());
        };
        fight_assets_->skeleton = load_model("mdl_skeleton");
        fight_assets_->body = load_model("mdl_body");
        fight_assets_->head = load_model("mdl_head");
        // The default Fists = no weapon model (JS: Fists has no Model).
        fight_assets_->weapon = sf2::scene::Model{};
        fight_assets_->armor = sf2::scene::Model{};  // Body default
        fight_assets_->helm = sf2::scene::Model{};   // Head default
        // Retain the models archive + seed the part cache (no re-parse) so a
        // fight can build each warrior's OWN equipment model (JS `xc.cM`
        // L809-810 -> `Yc.load` L568); see FightAssets::merge_names.
        fight_assets_->model_archive = models;
        fight_assets_->model_cache.emplace("mdl_skeleton", fight_assets_->skeleton);
        fight_assets_->model_cache.emplace("mdl_body", fight_assets_->body);
        fight_assets_->model_cache.emplace("mdl_head", fight_assets_->head);
        fight_assets_->rebuild_merged();

        // The Punchbag dummy merge (hub display only — see FightAssets).
        // Inner-guarded so a missing bag entry can never endanger the base
        // fight assets above (the outer catch would reset everything).
        try {
            fight_assets_->bag_skeleton = load_model("mdl_skeleton_punching_bag");
            fight_assets_->bag_body = load_model("mdl_punching_bag");
            fight_assets_->merged_bag = sf2::scene::build_fighter_model(
                {fight_assets_->bag_skeleton, fight_assets_->bag_body});
            fight_assets_->model_cache.emplace("mdl_skeleton_punching_bag",
                                               fight_assets_->bag_skeleton);
            fight_assets_->model_cache.emplace("mdl_punching_bag",
                                               fight_assets_->bag_body);
            // The bag's COM (== the top-mount Node12, bind Y=+335) is 226
            // units above its NPivot (Y=+109). `Fighter::sample` now anchors
            // on the model's PivotNode bone (Wave U general fix), so the bag
            // lands on NPivot directly and NO bag-scoped COM re-point is
            // needed (the old patch was a no-op once the general fix landed).
            std::fprintf(stdout, "[assets] punchbag dummy bones=%zu tris=%zu capsules=%zu\n",
                         fight_assets_->merged_bag.bones.size(),
                         fight_assets_->merged_bag.resolved_tris.size(),
                         fight_assets_->merged_bag.capsules.size());
            std::fflush(stdout);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[assets] punchbag dummy skipped: %s\n", e.what());
        }

        const std::vector<sf2::data::archive_entry> anim =
            load_archive(res + "/animations.b22c72ff.dat");
        const std::vector<sf2::data::archive_entry> anim_dojo =
            load_archive(res + "/animations_dojo.3314a7de.dat");
        for (const auto& e : anim) {
            fight_assets_->clips.emplace(
                e.name, sf2::data::anim_clip_parse(e.name, e.data.data(), e.data.size()));
        }
        for (const auto& e : anim_dojo) {
            fight_assets_->clips.emplace(
                e.name, sf2::data::anim_clip_parse(e.name, e.data.data(), e.data.size()));
        }
        // [probe] SF2_TRACE_CLIPS=1: dump the animation-archive entry names
        // (the game's animation vocabulary the AI's tactic rows reference).
        if (std::getenv("SF2_TRACE_CLIPS") != nullptr) {
            std::fprintf(stdout, "[clips] %zu names\n", fight_assets_->clips.size());
            for (const auto& kv : fight_assets_->clips) {
                std::fprintf(stdout, "[clip] %s\n", kv.first.c_str());
            }
            std::fflush(stdout);
        }

        // Magic effect atlases (the real `magic/*.json` registry, packed in
        // the zstd archive). Registers the frames + publishes the Sequence
        // frame runs for the descriptor build (magic_effects.cpp).
        load_magic_atlas_bundle(*this, res);

        const std::string moves_xml = extracted_xml("moves.xml");
        // JS `Fa.zcb` (L30154) — the `PackName` availability set the registry
        // load filters against (`Fa.Ueb` L30040-30044).
        const std::set<std::string> available_move_packs = move_pack_availability();
        if (!sf2::scene::parse_moves(moves_xml, fight_assets_->moves,
                                     &fight_assets_->global_triggers,
                                     &available_move_packs)) {
            throw std::runtime_error("parse_moves failed");
        }
        std::fprintf(stdout, "[moves] parsed %zu moves, %zu global <Triggers>\n",
                     fight_assets_->moves.size(), fight_assets_->global_triggers.size());
        std::fflush(stdout);

        const std::string t_settings = extracted_xml("tactic_settings.xml");
        sf2::scene::parse_tactic_settings(t_settings, fight_assets_->tactic_defs);

        // Perk catalog (res/perks.xml `Be` defs) for the fight trigger bus.
        try {
            fight_assets_->perk_catalog =
                sf2::scene::parse_perks_xml(extracted_xml("perks.xml"));
        } catch (const std::exception& e) {
            std::fprintf(stderr, "app: perks.xml load failed: %s\n", e.what());
        }

        // The fists tactics file (the AI's decision tables). The PER-FIGHT
        // set is built by `select_tactics` (JS `P.CFa` L621-622); this boot
        // load keeps `tactics_sets` populated for the demos/fallbacks.
        {
            const std::string dir = res + "/tactics";
            fight_assets_->tactics_dir = dir;
            std::string t_file;
            for (const auto& entry : std::filesystem::directory_iterator(dir)) {
                const std::string name = entry.path().filename().string();
                if (name.rfind("fists_fists.", 0) == 0 && name.substr(name.size() - 4) == ".dat") {
                    t_file = entry.path().string();
                    break;
                }
            }
            if (!t_file.empty()) {
                const std::vector<std::uint8_t> t_bytes = read_file_bytes(t_file);
                fight_assets_->tactics_sets =
                    sf2::scene::tactics_parse_file(t_bytes.data(), t_bytes.size());
            }
        }

        // v=7 `aU` sub-frame offset tables (JS `Si.cxb` L654): `default.dat`
        // carries a v=7 block mapping each MOVE name to its `Jl` table
        // (`$R` labels + `bv` float rows). Attach them to the global move map
        // so the AI `Q6a` distance window can read `b.aU.xea(f,r)` (the port
        // previously skipped the v=7 block entirely).
        {
            std::string def_file;
            const std::string tdir = res + "/tactics";
            std::error_code dec;
            for (const auto& entry : std::filesystem::directory_iterator(tdir, dec)) {
                const std::string name = entry.path().filename().string();
                if (name.rfind("default.", 0) == 0 &&
                    name.substr(name.size() - 4) == ".dat") {
                    def_file = entry.path().string();
                    break;
                }
            }
            if (!def_file.empty()) {
                const std::vector<std::uint8_t> bytes = read_file_bytes(def_file);
                std::vector<sf2::scene::TacticsFile> parsed =
                    sf2::scene::tactics_parse_file(bytes.data(), bytes.size(),
                                                   /*pair=*/false);
                std::size_t attached = 0;
                for (sf2::scene::TacticsFile& tf : parsed) {
                    for (auto& kv : tf.subframes) {
                        auto it = fight_assets_->moves.find(kv.first);
                        if (it != fight_assets_->moves.end()) {
                            it->second.aU = std::move(kv.second);
                            ++attached;
                        }
                    }
                }
                std::fprintf(stdout, "[tactics] v7 aU sub-frame tables attached: %zu\n",
                             attached);
                std::fflush(stdout);
            }
        }

        std::fprintf(stdout, "[assets] merged fighter bones=%zu tris=%zu, moves=%zu, clips=%zu, tactics=%zu groups\n",
                     fight_assets_->merged.bones.size(),
                     fight_assets_->merged.resolved_tris.size(),
                     fight_assets_->moves.size(), fight_assets_->clips.size(),
                     fight_assets_->tactics_sets.size());
        std::fflush(stdout);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "app: fight assets load failed: %s\n", e.what());
        fight_assets_.reset();
    }

    // [Phase A3] The SFX engine: preloads the game's wav samples and
    // starts the audio device (its own thread — the game loop never
    // blocks). Falls back to a beep generator when no samples resolve.
    {
        sf2::audio::AudioEngine& sfx = sf2::audio::AudioEngine::instance();
        const bool ok = sfx.init(res_root_);
        std::fprintf(stdout, "[audio] engine %s\n", ok ? "OK" : "NO DEVICE (silent)");
        std::fflush(stdout);
    }

    boot_timeline_ = boot_timeline;
    boot();
    return true;
}

// Boot progress model: JS `Rg` (Preloader, sf2.502f0946.js @1014033, g="3F3")
// then `ad` (Loader, @1014648, g="3F4"), ported literally.
//
//   Rg.Ea (state==3):
//     kd==0: gMa(oi.V0(), 0, 95); when oi.kp() -> Ja.Vxb(); the `Ev` module
//            pass (ap,cp,$o,bp,dp); kd=1
//     kd==1: oE.update(); gMa(oE.x$a(), 95, 100)
//   Rg.gMa(a,b,c) @1014188: a = round(b + a/100*(c-b)); if changed -> n5(a)
//   Ev.update @596073: ONE module per frame, PZ++ on Kg
//   Ev.x$a()  @596102: WR.length==0 ? 100 : round(PZ/WR.length*100)
//
// The native asset load is synchronous in `init`, so phase 0 is the visual
// oi.V0() ramp and phase 1 is the real 5-module ramp (one Ev step per frame).
constexpr int kPreloadRampFrames = 45;  // phase 0: oi.V0() mapped 0 -> 95
constexpr int kEvModules = 5;           // `ap cp $o bp dp` (Rg.init @1014187)
constexpr int kBootLoaderFrames = 30;   // `ad.kp` @1014756: aHa > 30
constexpr int kBootSplashFrames = kPreloadRampFrames + kEvModules + kBootLoaderFrames;

// Real Preloader screen (JS `Rg` id 0) used by the default boot timeline.
class BootTimelinePreloaderScreen : public Screen {
public:
    explicit BootTimelinePreloaderScreen(ScreenManager& mgr)
        : Screen(mgr, "Preloader") {}
    ScreenId id() const override { return kScreenPreloader; }
    float transition_ot() const override { return 0.25f; }  // JS Rg.ot()
};

void App::boot() {
    // Boot to the Dojo home screen (screen 3) — the ORIGINAL starts in the
    // Dojo (the JS flow: Preloader(0) -> Loader(2) -> Dojo(3)), NOT in the
    // GeneralMenu (screen 8). The shell draws the Preloader/Loader art as a
    // boot overlay (JS `Rg` L1967 / `ad` L1969, PORT_AUDIT_UI §4.12); the
    // Dojo is pushed immediately so screen ids/inputs stay deterministic,
    // and the overlay is draw-only (skipped when headless).
    boot_splash_total_ = kBootSplashFrames;
    boot_splash_frames_ = kBootSplashFrames;

    // JS boot order, cited (`sf2.502f0946.js`): the Preloader's `Ev` modules
    // run at 95% BEFORE any scene is mounted — `bp.start` (offset 596328 /
    // `bp.g="243"`) raises `QUEST_EVENT_START_APPLICATION`, then `dp.start`
    // (596700 / `dp.g="245"`) calls `v.owb(); v.uwb()` -> `ha.F().Sf(
    // "QUEST_EVENT_SESSION")` (`v.uwb` offset 623231). Only AFTER both does
    // the Loader mount the scene (`ad.load` 1014478 / `Zd.load` 946574), and
    // that `wa.mp` ChangeTab (SceneFrom=Loader(2)) is the edge the shipped
    // `tutorial_quests.xml` chain observes (StoryTutorialWelcome on a fresh
    // NOT-END profile). The old order fired the Dojo ChangeTab FIRST and the
    // session events after — the tutorial then only ever ran when a harness
    // re-fired the Loader->Dojo edge (`set_fresh_tutorial`). This restores
    // the JS-exact order: session start, then the scene edge.
    // JS `Ev` module pass (@596053) in `Rg.init` add-order (@1014187):
    //   ap (@595487 g=241) / cp (@596860 g=244) / $o (@595462 g=240):
    //     data + world init (JS `td.Wdb`/`ra.load`/`P.zdb`/`p.F().Edb`/
    //     `id.ht().bya`/`Cc.F`) — already performed synchronously by `init`.
    //   bp (@596328 g=243): `Sf("QUEST_EVENT_START_APPLICATION")` @596356,
    //     then the login poll (`Zob`).
    //   dp (@596700 g=245): `v.owb(); v.uwb()` -> `Sf("QUEST_EVENT_SESSION")`.
    // The two events fire in THIS order BEFORE the Loader->Dojo edge
    // (`ad.load` @1014478 -> the Dojo `ChangeTab`), matching `Rg.Ea` kd=1.
    try {
        QuestJournal j;
        try {
            j.player_level = save_->load().level;
        } catch (const std::exception&) {
        }
        // ap / cp / $o
        // bp
        quest_engine().fire(*this, "ApplicationStart", j);
        // dp
        quest_engine().fire(*this, "SessionStart", j);
    } catch (const std::exception&) {
    }

    std::fprintf(stdout,
                 "[boot] Rg(@1014033) preload %d frames 0->95%%; Ev(@596053) %d modules "
                 "ap(241),cp(244),$o(240),bp(243),dp(245) -> 95,96,97,98,99,100%%; "
                 "ad(@1014648) aHa>30 hold %d frames; total %d frames\n",
                 kPreloadRampFrames, kEvModules, kBootLoaderFrames, kBootSplashFrames);
    std::fflush(stdout);
    if (boot_timeline_) {
        // Real JS timeline: async boot leaves the stack empty for 20 frames,
        // Preloader mounts at frame 21 (EnterSingle 0.25s fade -> state3 at
        // tick 37), and the Loader->Dojo edge pushes Dojo at frame 142 (TKa:
        // old5/new0 tick143, old6/new1 tick144, QQ(Preloader)=1s -> new2
        // tick204, ot/2 fade -> Dojo3 tick220). Matches oracle_boot_nav.
        boot_splash_total_ = kBootSplashFrames;
        boot_splash_frames_ = 0;
        boot_timeline_frame_ = 0;
        boot_timeline_stage_ = 0;
        std::fprintf(stdout, "[screen] boot timeline armed (Preloader at frame 21, "
                             "Dojo at frame 142)\n");
        std::fflush(stdout);
        return;
    }
    std::fprintf(stdout, "[screen] boot: Preloader(0) -> Loader(2) -> Dojo(3)\n");
    std::fflush(stdout);
    // The Loader->Dojo edge (`ad.load` by `TGa`): the logical source scene is
    // Loader(2), never the empty boot stack's "" (None).
    screens_->push(make_screen(*screens_, kScreenDojo), "Loader");
}

// JS `Rg.Ea`/`Rg.gMa` (@1014081/@1014188) + `Ev.x$a` (@596102), ported as one
// integer function: phase 0 = `round(0 + oi.V0()/100*(95-0))` over
// `kPreloadRampFrames`; phase 1 = `round(95 + Ev.x$a()/100*(100-95))` where
// `Ev.x$a() = round(PZ/5*100)` advances one module per frame (PZ = 0..5 ->
// 95,96,97,98,99,100). 100 once the Ev pass ends (the `ad` Loader takes over).
int App::boot_progress_pct() const {
    int elapsed = boot_splash_total_ - boot_splash_frames_;
    if (elapsed <= 0) return 0;
    if (boot_splash_total_ > kBootSplashFrames) {
        // Timeline boot stretches the same 80-frame Rg/Ev progress model over
        // the measured 121-frame Preloader window (last 30 frames = Loader).
        const int span = boot_splash_total_ - kBootLoaderFrames;
        if (span > 0 && elapsed < span) {
            elapsed = (elapsed * kBootSplashFrames) / span;
        } else {
            elapsed = kBootSplashFrames;
        }
    }
    if (elapsed < kPreloadRampFrames) {
        const int load = (elapsed * 100) / kPreloadRampFrames;  // oi.V0()
        return (load * 95 + 50) / 100;                          // gMa(load, 0, 95)
    }
    const int pz = elapsed - kPreloadRampFrames;  // Ev.PZ, one per frame
    if (pz >= kEvModules) return 100;
    const int x = (pz * 100) / kEvModules;  // Ev.x$a()
    return 95 + (x * 5 + 50) / 100;         // gMa(x, 95, 100)
}

void App::set_fresh_tutorial(bool on) {
    fresh_tutorial_ = on;
    if (!on || screens_ == nullptr || save_ == nullptr) return;
    // JS `v.qwa` (L1212) -> `QUEST_EVENT_CHANGE_TAB` on the Loader->Dojo
    // edge: the harness arms the fresh tutorial AFTER boot, so replay that
    // edge here to start `StoryTutorialWelcome` (step == NotStarted).
    try {
        QuestJournal j;
        j.scene_from = "Loader";
        j.scene_to = "Dojo";
        try {
            j.player_level = save_->load().level;
        } catch (const std::exception&) {
        }
        quest_engine().fire(*this, "ChangeTab", j);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[quest] fresh tutorial arm failed: %s\n", e.what());
    }
}

void App::finish_tutorial_handoff() {
    // Land the post-tutorial seed (oracle harness: `Tutorial="END"`). The
    // chain tail (STEP_BUY_ITEM -> ... -> END) needs the player's shop/map/
    // boss navigation (engine records only, never navigates) — the port
    // hands off so the seeded fidelity states run clean.
    quest_engine().clear_dialogs();
    try {
        WarriorSave w = save_->load();
        if (w.story_step() != "END") {
            w.set_story_step("END");
            save_->save(w);
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[quest] tutorial handoff save failed: %s\n", e.what());
    }
    std::fprintf(stdout, "[quest] tutorial handoff: step -> END (post-tutorial seed)\n");
    std::fflush(stdout);
}

// JS `b.wheelDelta[1] += a.deltaY | 0` (L78159) + `Lw` (L78231):
// `wheelDelta[0] = wheelDelta[1]; wheelDelta[1] = 0`. GLFW cannot poll the
// wheel, so the scroll callback accumulates in `g_wheel_accum` and
// `poll_input` publishes the value for the next `update_fixed`.
void App::inject_wheel(float delta) { g_wheel_accum += static_cast<double>(delta); }

void App::poll_input() {
    pointer_.pressed = false;
    pointer_.wheel = static_cast<float>(g_wheel_accum);
    if (injected_click_pending_) {
        pointer_.x = injected_x_;
        pointer_.y = injected_y_;
        pointer_.down = true;
        // Only the FIRST pending step is a pressed edge (the subsequent
        // steps are the held button). Without this, every pending step
        // re-triggers pressed consumers (a buy/equip click fired 3x).
        pointer_.pressed = injected_click_steps_ == 3;
        std::fprintf(stdout, "[input] injected click at (%.0f, %.0f) steps left=%d\n", pointer_.x,
                     pointer_.y, injected_click_steps_);
        std::fflush(stdout);
        // [dev panel] the injected path returns before the real-pointer
        // section, so it must feed the modal here as well (harness captures).
        if (dev_panel_is_open()) {
            (void)dev_panel_consume(*this);
            pointer_.pressed = false;
        }
        return;
    }
    // The real pointer comes from GLFW callbacks in the platform layer; for
    // this phase the shell polls the mouse button + cursor position. The
    // cursor is read BEFORE the button edge so the press log carries the
    // coordinates the screens will hit-test with (interactive verification:
    // one line per real click; the injected path returned above).
    double x = 0.0, y = 0.0;
    glfwGetCursorPos(renderer_->window(), &x, &y);
    if (injected_pointer_) {
        x = injected_pointer_x_;
        y = injected_pointer_y_;
    }
    pointer_.x = x;
    pointer_.y = y;
    int button = glfwGetMouseButton(renderer_->window(), GLFW_MOUSE_BUTTON_LEFT);
    bool down = button == GLFW_PRESS;
    if (down && !pointer_.down) {
        pointer_.pressed = true;
        std::fprintf(stdout, "[input] press at (%.0f, %.0f)\n", x, y);
        std::fflush(stdout);
    }
    pointer_.down = down;
    // [dev panel] while open it owns the pointer: consume the press so no
    // screen behind it reacts, then stop (the keyboard stays live so `5`
    // can close it).
    if (dev_panel_is_open()) {
        (void)dev_panel_consume(*this);
        pointer_.pressed = false;
    }

    // Keyboard: poll the fight keys and route edge transitions to the top
    // screen (JS `Ik` keydown/keyup -> the fight input path). Each physical
    // GLFW key keeps its OWN held edge: binding two keys to one action must
    // not make them share a flag (that emitted a phantom release of the
    // partner every frame while either was held — see `fight_keys_down_`).
    //
    // The polled set must deliver EVERY key the JS key map can produce plus
    // the shell's non-fight keys (JS `Gz` L24 builds `Os.v` with Space/
    // Escape/Enter/arrows; `Za.bbb` L456 wires the keydown/keyup). The old
    // set omitted Escape(256)/P(80)/Enter(257)/O(79)/Q(81) and carried a
    // non-JS `B` — a pressed key that is never polled delivers no edge at
    // all. The JS fight controls are `sc.OD` (`Af.oUa` L2472): A/S/D/W +
    // K/L/O/P/J/Q (no B).
    static const int kFightKeys[] = {
        GLFW_KEY_ESCAPE, GLFW_KEY_ENTER,
        GLFW_KEY_A, GLFW_KEY_LEFT, GLFW_KEY_D, GLFW_KEY_RIGHT,
        GLFW_KEY_W, GLFW_KEY_UP, GLFW_KEY_S, GLFW_KEY_DOWN,
        GLFW_KEY_SPACE, GLFW_KEY_J, GLFW_KEY_K, GLFW_KEY_L,
        GLFW_KEY_O, GLFW_KEY_P, GLFW_KEY_Q,
    };
    for (const int glfw_key : kFightKeys) {
        const bool now_down = glfwGetKey(renderer_->window(), glfw_key) == GLFW_PRESS;
        const bool was_down = fight_keys_down_.count(glfw_key) != 0;
        // [probe] `SF2_TRACE_INPUT=1`: record every fight-key edge in the ORACLE
        // tape's units (`atframe <fight.frame> keydown|keyup <code>`), so the
        // player's own fight can be replayed in the JS build with
        // `OracleShell --input-script`. GLFW letter keys equal their ASCII codes,
        // which is what the JS key map uses (D=68, K=75, L=76, ...), so the
        // recorded code is directly usable in a tape.
        auto record_edge = [&](int code, bool down) {
            if (std::getenv("SF2_TRACE_INPUT") == nullptr) return;
            const int f = sf2::scene::trace_fight_frame();
            if (f < 0) return;
            std::fprintf(stdout, "atframe %d %s %d\n", f, down ? "keydown" : "keyup",
                         code);
            std::fflush(stdout);
        };
        if (now_down && !was_down) {
            fight_keys_down_.insert(glfw_key);
            record_edge(glfw_key, true);
            // Route the edge through the GLOBAL key dispatcher, like the digit
            // keys below: the JS dialog owns Escape (`od.aa` L61719) on EVERY
            // screen, so a windowed Esc must close the open quest modal before
            // the fight screen can see it. The old direct `on_key` call skipped
            // `App::inject_key` and left 551 of 702 dialogs un-closable with
            // the keyboard in a real window (the gate only drives inject_key).
            dispatch_polled_key(glfw_key, true);
        } else if (!now_down && was_down) {
            fight_keys_down_.erase(glfw_key);
            record_edge(glfw_key, false);
            dispatch_polled_key(glfw_key, false);
        }
    }

    // [debug overlay] The digit keys were never polled (the fight set above has
    // no 0..9), so pressing 1..4 in a real window did nothing. Poll them and
    // route through `inject_key`, which gives the overlay first refusal and
    // then falls through to the screen.
    static const int kDigitKeys[] = {
        GLFW_KEY_0, GLFW_KEY_1, GLFW_KEY_2, GLFW_KEY_3, GLFW_KEY_4,
        GLFW_KEY_5, GLFW_KEY_6, GLFW_KEY_7, GLFW_KEY_8, GLFW_KEY_9,
    };
    for (const int glfw_key : kDigitKeys) {
        const bool now_down = glfwGetKey(renderer_->window(), glfw_key) == GLFW_PRESS;
        const bool was_down = fight_keys_down_.count(glfw_key) != 0;
        if (now_down && !was_down) {
            fight_keys_down_.insert(glfw_key);
            inject_key(glfw_key, true);
        } else if (!now_down && was_down) {
            fight_keys_down_.erase(glfw_key);
            inject_key(glfw_key, false);
        }
    }

    // --- the real gamepad (JS `rf.Y3` @1242643 -> `hu` @234244) ------------
    // Poll the first gamepad, fold its face buttons + left-stick pseudo-buttons
    // (100..103, deadzone `rf.O6` = 0.5) into the held index set, merge the
    // harness injection, and route each CHANGED index as a `hu` edge. The JS
    // `rf` also emits noise events, hence the edge (not level) routing.
    gamepad_held_.clear();
    for (const auto& kv : gamepad_injected_) {
        if (kv.second) gamepad_held_.insert(kv.first);
    }
    if (glfwJoystickIsGamepad(GLFW_JOYSTICK_1) == GLFW_TRUE) {
        GLFWgamepadstate gs;
        if (glfwGetGamepadState(GLFW_JOYSTICK_1, &gs) == GLFW_TRUE) {
            for (int b = 0; b < GLFW_GAMEPAD_BUTTON_LAST; ++b) {
                if (gs.buttons[b] == GLFW_PRESS) gamepad_held_.insert(b);
            }
            for (int axis = 0; axis < 2; ++axis) {
                const float v = gs.axes[axis];
                const int lo = 100 + axis * 2;
                if (v < -0.5f) {
                    gamepad_held_.insert(lo);
                } else if (v > 0.5f) {
                    gamepad_held_.insert(lo + 1);
                }
            }
        }
    }
    if (screens_ != nullptr && screens_->top() != nullptr) {
        for (const int idx : gamepad_held_) {
            if (gamepad_prev_.count(idx) == 0) {
                route_gamepad_input(*screens_->top(), idx, true);
            }
        }
        for (const int idx : gamepad_prev_) {
            if (gamepad_held_.count(idx) == 0) {
                route_gamepad_input(*screens_->top(), idx, false);
            }
        }
    }
    gamepad_prev_ = gamepad_held_;

    // --- the JS `fb` debug/cheat keys (@222987) ---------------------------
    // Ctrl-gated (`c&1`) and keydown-only. The `Gz` code comes from the full
    // keyboard map; only the fight screen decodes the actions.
    //
    // The polled set is EXACTLY the `fb.IE` (readable.js:17902) switch cases,
    // resolved to their GLFW keys. `fb.IE` handles 135 (ArrowRight, `Gz` L24
    // `a("ArrowRight",135)`) alongside 61 (Equal) — both `fb.Lf(3)`. The old
    // table had 34 keys and omitted GLFW_KEY_RIGHT, so `debug_action_for_code`'s
    // `case 135` was dead and Ctrl+ArrowRight (a live JS cheat) never fired.
    {
        const bool ctrl =
            glfwGetKey(renderer_->window(), GLFW_KEY_LEFT_CONTROL) == GLFW_PRESS ||
            glfwGetKey(renderer_->window(), GLFW_KEY_RIGHT_CONTROL) == GLFW_PRESS;
        static const int kDebugKeys[35] = {
            GLFW_KEY_0, GLFW_KEY_1, GLFW_KEY_2, GLFW_KEY_3, GLFW_KEY_4,
            GLFW_KEY_5, GLFW_KEY_6, GLFW_KEY_7, GLFW_KEY_8, GLFW_KEY_9,
            GLFW_KEY_B, GLFW_KEY_M, GLFW_KEY_U,
            GLFW_KEY_F1, GLFW_KEY_F3, GLFW_KEY_F4, GLFW_KEY_F5, GLFW_KEY_F6,
            GLFW_KEY_F7, GLFW_KEY_F10, GLFW_KEY_F11, GLFW_KEY_F12,
            GLFW_KEY_MINUS, GLFW_KEY_EQUAL, GLFW_KEY_RIGHT,
            GLFW_KEY_KP_0, GLFW_KEY_KP_1, GLFW_KEY_KP_2, GLFW_KEY_KP_3,
            GLFW_KEY_KP_4, GLFW_KEY_KP_5, GLFW_KEY_KP_6, GLFW_KEY_KP_7,
            GLFW_KEY_KP_8, GLFW_KEY_KP_9,
        };
        for (int di = 0; di < 35; ++di) {
            const bool now_down =
                glfwGetKey(renderer_->window(), kDebugKeys[di]) == GLFW_PRESS;
            if (now_down && debug_keys_down_[di] == 0 &&
                kDebugKeys[di] == GLFW_KEY_5) {
                // [dev panel] the tester's cheat panel (the fight overlay owns
                // 1..4; 5 is free everywhere).
                dev_panel_toggle();
            } else if (now_down && debug_keys_down_[di] == 0 &&
                screens_ != nullptr && screens_->top() != nullptr) {
                route_debug_key(*screens_->top(),
                                sf2::app::FightScreen::js_code_for_glfw(kDebugKeys[di]),
                                ctrl, true);
            }
            debug_keys_down_[di] = now_down ? 1 : 0;
        }
    }
}

void App::update_fixed(float dt) {
    // Boot overlay countdown (JS `Rg`/`ad`), one step per fixed update.
    if (boot_splash_frames_ > 0) {
        --boot_splash_frames_;
    }
    // Scene-transition Loader hold (`ad.kp` @1014756: `aHa>30` after the target
    // scene's assets resolve). The port loads assets synchronously, so the
    // 30-frame "Loading 100%" hold is the visible part of a menu/fight change.
    if (scene_loader_frames_ > 0) {
        --scene_loader_frames_;
    }
    // [probe, authorised] `SF2_STALL_MS=<ms>`: sleep ONCE inside a fixed step
    // (after the boot frames), so the port's accumulated game clock (`p.Dc`,
    // `WarriorSave::live_clock`) and the wall clock can be compared in a single
    // run. The JS clock is `Math.round(Date.now())` every second, so it never
    // loses time to a stall; the port's `+= dt` does (the present loop clamps
    // the frame dt to 0.25 s).
    long long stall_wall = 0;
    if (const char* stall_ms = std::getenv("SF2_STALL_MS")) {
        static bool stall_done = false;
        int stall_frame = 6;
        if (const char* sf = std::getenv("SF2_STALL_FRAME")) {
            stall_frame = std::atoi(sf);
        }
        if (!stall_done && frame_count_ > stall_frame) {
            stall_done = true;
            const long long w0 = static_cast<long long>(WarriorSave::wall_now());
            Sleep(static_cast<DWORD>(std::atoi(stall_ms)));
            stall_wall = static_cast<long long>(WarriorSave::wall_now()) - w0;
        }
    }
    // Advance the game clock: DONE once per presented frame in `update()`
    // (raw, unclamped — JS `Pg.xeb` L1638). `update_fixed` must NOT add the
    // fixed step again (that both double-counted and lost stalls).
    if (stall_wall > 0) {
        g_clock_stall_pending = true;
        std::fprintf(stdout,
                     "[clock] injected stall %lld s: game clock += %.3f, wall += %lld"
                     " -> drift %lld s (live=%.2f wall=%lld)\n",
                     stall_wall, static_cast<double>(dt), stall_wall,
                     stall_wall - static_cast<long long>(dt),
                     WarriorSave::live_clock(),
                     static_cast<long long>(WarriorSave::wall_now()));
        std::fflush(stdout);
    }
    // [FIX headless determinism] The `Ss.pxb` cue throttle keeps its OWN
    // fixed-step clock (see `audio_clock_`): `live_clock` now tracks the raw
    // presented dt, and feeding that into the throttle shifted the audio
    // event counts (measured boss-lynx 3->5, kusarigama 4->6).
    audio_clock_ += static_cast<double>(dt);
    sf2::audio::AudioEngine::instance().set_game_clock(audio_clock_);
    // JS `Hb.Oh` listener `xx()` (L100049): `this.Zma(p.Dc)` — the energy
    // regeneration tick (`p.o.dk` toward `v.$Ca()`, one unit per `v.YE`).
    sf2::app::tick_energy(*this);
    if (boot_timeline_) {
        ++boot_timeline_frame_;
        if (boot_timeline_stage_ == 0 && boot_timeline_frame_ == 21) {
            boot_splash_total_ = 142 - 21;  // 121-frame Preloader window
            boot_splash_frames_ = boot_splash_total_;
            if (!screens_->transitioning() && screens_->stack().empty()) {
                screens_->push(std::make_unique<BootTimelinePreloaderScreen>(*screens_));
            }
            boot_timeline_stage_ = 1;
            std::fprintf(stdout, "[screen] boot timeline: Preloader mounted (frame 21)\n");
            std::fflush(stdout);
        } else if (boot_timeline_stage_ == 1 && boot_timeline_frame_ == 142) {
            screens_->push(make_screen(*screens_, kScreenDojo), "Loader");
            boot_timeline_stage_ = 2;
            std::fprintf(stdout, "[screen] boot timeline: Dojo mounted (frame 142)\n");
            std::fflush(stdout);
        }
    }
    screens_->update(dt);
    // JS `Cf`/`ur` (L970063/L968929): the achievement-unlock toast is a GLOBAL
    // root-layer node, ticked once per fixed step (the `ur.aa` 0.5/1.5/1.0 s
    // state machine) independent of which screen is on top.
    sf2::app::tick_global_achievement_toasts(*this);
    // Quest live actions: resume deferred `Wait` runs + perform the queued
    // scene/shop navigation. Runs AFTER the screen update so a `mp` push never
    // re-enters the ScreenManager iteration (the JS `mp` L477182 pushes from
    // the action's `S()`; the port defers to the fixed-step edge). Headless is
    // a no-op inside `tick`.
    if (quest_engine_) quest_engine_->tick(*this);
    // The wheel delta is consumed by this fixed step (`wheelDelta[0]` is the
    // frame value and `[1]` the accumulator, L78231).
    if (pointer_.wheel != 0.0f) pointer_.wheel = 0.0f;
    g_wheel_accum = 0.0;
}


// ===========================================================================
// [perf] Frame-time / CPU / GPU monitor (the [4] overlay panel + the [perf]
// log). Everything is sampled from the real present loop, so a micro-freeze
// shows up as a spike in `dt_ms` together with the screen it happened on.
// ===========================================================================
namespace {

struct PerfRing {
    static constexpr int kN = 600;  // ~10 s at 60 fps
    float ms[kN] = {};
    int head = 0;
    int count = 0;
    void push(float v) {
        ms[head] = v;
        head = (head + 1) % kN;
        if (count < kN) ++count;
    }
    float at(int i) const {  // 0 = oldest of the live window
        return ms[(head - count + i + kN) % kN];
    }
};

struct PerfState {
    PerfRing ring;
    double dt_ms = 16.7;      // last presented frame
    double avg_ms = 16.7;     // mean over the window
    double low01_ms = 16.7;   // 0.1% low (mean of the slowest 0.1%)
    double update_ms = 0.0;   // CPU: the fixed-step block
    double render_ms = 0.0;   // CPU: submit + overlays
    double gpu_ms = -1.0;     // GPU: GL_TIME_ELAPSED of the previous pass
    int steps = 0;            // fixed steps run this frame
    double cpu = 0.0;         // system CPU load 0..1
    double proc = 0.0;        // this process, 0..1 of the whole machine
    unsigned long long frames = 0;
    std::string stage = "-";
    // rolling window for the once-a-second log line
    double log_acc = 0.0;
    int log_frames = 0;
    double log_ms = 0.0;
    // CPU counters
    unsigned long long prev_idle = 0, prev_kern = 0, prev_user = 0;
    unsigned long long prev_pk = 0, prev_pu = 0;
    double prev_wall = 0.0;
    bool have_sys = false;
};

PerfState g_perf;

// GPU pass timing (GL_TIME_ELAPSED, read one frame late).
GLuint g_gpu_q[2] = {0, 0};
int g_gpu_qi = 0;
bool g_gpu_init = false;
bool g_gpu_ok = true;

void perf_gpu_begin() {
    if (!g_gpu_ok) return;
    if (!g_gpu_init) {
        if (sf2::render::gl::glGenQueries == nullptr ||
            sf2::render::gl::glBeginQuery == nullptr) {
            g_gpu_ok = false;
            return;
        }
        sf2::render::gl::glGenQueries(2, g_gpu_q);
        g_gpu_init = true;
        if (sf2::render::gl::glGetString != nullptr) {
            const unsigned char* rend =
                sf2::render::gl::glGetString(0x1F01);  // GL_RENDERER
            const unsigned char* ver =
                sf2::render::gl::glGetString(0x1F02);  // GL_VERSION
            std::fprintf(stdout, "[perf] gl renderer=%s version=%s\n",
                         rend != nullptr ? reinterpret_cast<const char*>(rend)
                                         : "?",
                         ver != nullptr ? reinterpret_cast<const char*>(ver)
                                        : "?");
            std::fflush(stdout);
        }
    }
    const int prev = g_gpu_qi ^ 1;
    GLint avail = 0;
    sf2::render::gl::glGetQueryObjectiv(g_gpu_q[prev], GL_QUERY_RESULT_AVAILABLE,
                                        &avail);
    if (avail != 0) {
        unsigned long long ns = 0;
        sf2::render::gl::glGetQueryObjectui64v(g_gpu_q[prev], GL_QUERY_RESULT,
                                               &ns);
        g_perf.gpu_ms = static_cast<double>(ns) / 1.0e6;
    }
    sf2::render::gl::glBeginQuery(GL_TIME_ELAPSED, g_gpu_q[g_gpu_qi]);
}

void perf_gpu_end() {
    if (!g_gpu_ok || !g_gpu_init) return;
    sf2::render::gl::glEndQuery(GL_TIME_ELAPSED);
    g_gpu_qi ^= 1;
}

// System + process CPU load (delta of the kernel counters, once per second).
void perf_cpu_sample(double now) {
    if (!g_perf.have_sys || now - g_perf.prev_wall >= 1.0) {
        FILETIME idle, kern, user, pk, pu, dummy;
        if (GetSystemTimes(&idle, &kern, &user) &&
            GetProcessTimes(GetCurrentProcess(), &dummy, &dummy, &pk, &pu)) {
            auto q = [](const FILETIME& f) {
                return (static_cast<unsigned long long>(f.dwHighDateTime) << 32) |
                       f.dwLowDateTime;
            };
            const unsigned long long i2 = q(idle), k2 = q(kern), u2 = q(user);
            const unsigned long long pk2 = q(pk), pu2 = q(pu);
            if (g_perf.have_sys) {
                const double dk = static_cast<double>(k2 - g_perf.prev_kern);
                const double du = static_cast<double>(u2 - g_perf.prev_user);
                const double di = static_cast<double>(i2 - g_perf.prev_idle);
                const double total = dk + du;
                if (total > 0.0) {
                    g_perf.cpu = (total - di) / total;
                    if (g_perf.cpu < 0.0) g_perf.cpu = 0.0;
                    if (g_perf.cpu > 1.0) g_perf.cpu = 1.0;
                    g_perf.proc =
                        (static_cast<double>(pk2 - g_perf.prev_pk) +
                         static_cast<double>(pu2 - g_perf.prev_pu)) /
                        total;
                }
            }
            g_perf.prev_idle = i2;
            g_perf.prev_kern = k2;
            g_perf.prev_user = u2;
            g_perf.prev_pk = pk2;
            g_perf.prev_pu = pu2;
            g_perf.have_sys = true;
            g_perf.prev_wall = now;
        }
    }
}

// The 0.1% low: the mean of the slowest 0.1% frames of the window.
void perf_recompute() {
    const int n = g_perf.ring.count;
    if (n <= 0) return;
    double sum = 0.0;
    for (int i = 0; i < n; ++i) sum += g_perf.ring.at(i);
    g_perf.avg_ms = sum / n;
    int worst = static_cast<int>(static_cast<double>(n) * 0.001);
    if (worst < 1) worst = 1;
    std::vector<float> v;
    v.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) v.push_back(g_perf.ring.at(i));
    std::sort(v.begin(), v.end(), std::greater<float>());
    double wsum = 0.0;
    for (int i = 0; i < worst && i < n; ++i) wsum += v[static_cast<std::size_t>(i)];
    g_perf.low01_ms = wsum / worst;
}

// Called once per presented frame.
void perf_commit(double dt_s, double update_ms, double render_ms, int steps,
                 const std::string& stage, bool log_on) {
    const double ms = dt_s * 1000.0;
    if (ms > 0.0 && ms < 5000.0) g_perf.ring.push(static_cast<float>(ms));
    g_perf.dt_ms = ms;
    g_perf.update_ms = update_ms;
    g_perf.render_ms = render_ms;
    g_perf.steps = steps;
    g_perf.stage = stage;
    ++g_perf.frames;
    if ((g_perf.frames & 15ull) == 0ull) perf_recompute();

    // once-a-second summary
    g_perf.log_acc += dt_s;
    g_perf.log_ms += ms;
    ++g_perf.log_frames;
    if (g_perf.log_acc >= 1.0) {
        const double avg = g_perf.log_ms / (g_perf.log_frames > 0 ? g_perf.log_frames : 1);
        std::fprintf(stdout,
                     "[perf] fps=%.1f avg=%.1f low0.1=%.1f frame=%.2fms "
                     "update=%.2f render=%.2f gpu=%.2fms cpu=%.0f%% proc=%.0f%% "
                     "steps=%d stage=%s\n",
                     ms > 0.0 ? 1000.0 / ms : 0.0,
                     avg > 0.0 ? 1000.0 / avg : 0.0,
                     g_perf.low01_ms > 0.0 ? 1000.0 / g_perf.low01_ms : 0.0,
                     ms, update_ms, render_ms, g_perf.gpu_ms, g_perf.cpu * 100.0,
                     g_perf.proc * 100.0, steps, stage.c_str());
        std::fflush(stdout);
        g_perf.log_acc = 0.0;
        g_perf.log_frames = 0;
        g_perf.log_ms = 0.0;
    }
    // a spike: anything well over the frame budget, at most 4 lines a second
    if (log_on && ms > 25.0) {
        std::fprintf(stdout,
                     "[perf] SPIKE frame=%.2fms fps=%.1f update=%.2f "
                     "render=%.2f gpu=%.2fms stage=%s\n",
                     ms, ms > 0.0 ? 1000.0 / ms : 0.0, update_ms, render_ms,
                     g_perf.gpu_ms, stage.c_str());
        std::fflush(stdout);
    }
}

// The screen a frame was spent on (the [perf] log's "what was running").
std::string perf_stage_name(sf2::app::ScreenManager* screens) {
    if (screens == nullptr) return "boot";
    return "screen=" + std::to_string(static_cast<int>(screens->current_id()));
}

}  // namespace

void App::render_frame() {
    perf_gpu_begin();
    const bool tr = std::getenv("SF2_TRACE_RENDER") != nullptr;
    const double rt0 = tr ? glfwGetTime() : 0.0;
    sf2::render::Camera camera;
    camera.view_w = static_cast<float>(view_w_);
    camera.view_h = static_cast<float>(view_h_);
    renderer_->begin_frame(camera);
    const double rt1 = tr ? glfwGetTime() : 0.0;
    screens_->render(*this);
    const double rt2 = tr ? glfwGetTime() : 0.0;
    // JS `Cf`/`ur` (L970063/L968929): the global achievement-unlock toast draws
    // over every screen (it lives on `L.K.root`, not the fight screen).
    sf2::app::draw_global_achievement_toast(*this);
    // Boot overlay (JS `Rg`/`ad`). Headless runs skip the draw so captures
    // and goldens stay byte-stable (the countdown still runs).
    if (boot_splash_frames_ > 0 && headless_frames_ == 0) {
        draw_boot_splash();
    } else if (scene_loader_frames_ > 0 && headless_frames_ == 0) {
        // A menu/fight scene change: the JS `ad` Loader (scene 2) shows the
        // logo + "Loading 100%" while the target scene mounts.
        draw_boot_splash(/*force_loader=*/true);
    }
    draw_ui_overlays(*this);
    draw_debug_overlay(*this);
    // [dev panel] key `5`: modal over everything (its own backdrop).
    dev_panel_draw(*this, *renderer_);
    const double rt3 = tr ? glfwGetTime() : 0.0;
    // [UI LOG] close the per-frame quad list (`SF2_TRACE_UI=1`).
    if (renderer_ != nullptr) renderer_->batch().ui_frame_tick();
    renderer_->end_frame();
    const double rt4 = tr ? glfwGetTime() : 0.0;
    if (tr) {
        // [probe, authorised] CPU split of the frame: where the render cost
        // actually goes (the reported "fps dropped to 20", render 47 ms vs
        // update 4 ms). One line per second.
        static double acc = 0.0;
        static double s_screen = 0.0, s_ovl = 0.0, s_end = 0.0, s_begin = 0.0;
        static int n = 0;
        s_begin += rt1 - rt0;
        s_screen += rt2 - rt1;
        s_ovl += rt3 - rt2;
        s_end += rt4 - rt3;
        ++n;
        acc += rt4 - rt0;
        if (acc >= 1.0) {
            std::fprintf(stdout,
                         "[rnd] screen=%d %s begin=%.2f scene=%.2f overlays=%.2f "
                         "swap=%.2f total=%.2f ms/frame\n",
                         static_cast<int>(screens_->current_id()),
                         perf_stage_name(screens_.get()),
                         s_begin / n * 1000.0, s_screen / n * 1000.0,
                         s_ovl / n * 1000.0, s_end / n * 1000.0, acc / n * 1000.0);
            std::fflush(stdout);
            acc = 0.0; n = 0; s_begin = s_screen = s_ovl = s_end = 0.0;
        }
    }
    perf_gpu_end();
}

void App::begin_scene_loader() {
    // JS `ad` Loader mount on a scene change (`Zd.load` @946574 -> `ad.load`
    // @1014478); `ad.kp` (@1014756) holds "Loading 100%" for `aHa>30` frames
    // after the target scene's assets resolve. Assets load synchronously in
    // the port, so arm the same 30-frame hold (skipped during boot, which
    // already runs the full `Rg` -> `ad` overlay).
    if (boot_splash_frames_ <= 0) {
        scene_loader_frames_ = 30;
        std::fprintf(stdout, "[screen] ad Loader armed (30 frames) — target scene assets uncached\n");
        std::fflush(stdout);
    }
}

void App::draw_boot_splash(bool force_loader) {
    // JS `Rg`/`Tk` (L1967, L87-90) Preloader -> `ad` (L1969) Loader.
    // `Tk` layout (cast id 278, scroll id 274) + the localized
    // `splash/loading{lang}` BMF (ids 276/277, `ea` L87-88) with the UTF-8
    // glyph path are implemented below. The `Rg.Ea` state-3 progress is the
    // `boot_progress_pct()` model: phase 0 = `gMa(oi.V0(),0,95)`, then the
    // `Ev` (@596053) pass `ap(241),cp(244),$o(240),bp(243),dp(245)` feeding
    // `gMa(Ev.x$a(),95,100)` = 95,96,97,98,99,100 (one module per frame);
    // `ad.kp` (@1014756) then holds "Loading 100%" for `aHa>30` frames.
    // DOCUMENTED NATIVE APPROXIMATION (PORT_AUDIT_UI §4.12) — the JS DOES
    // gate on async completion, but the native model has no async to gate on:
    //   * `Rg.Ea` kd==0 (sf2.502f0946.js @1014081) shows `gMa(oi.V0(),0,95)`
    //     and only advances to kd==1 when `oi.kp()` is true. `oi` is the
    //     shared `ay` loader (@1229038 `kp()`: true once every queued asset id
    //     has data; @1229054 `V0()`: monotonic round(If.z0(Mf)*100)). In the
    //     browser those ids are fetched by XHR (`vz.load` @1233948), i.e. the
    //     0->95 phase is real, asynchronous byte progress.
    //   * kd==1 runs the `Ev` queue (@596053); `Ev.update` advances `PZ` ONLY
    //     when the current module sets `Kg`. Two modules set `Kg` from async
    //     callbacks: `$o` (@595699) via `mz.mpb(ha.F(), cb)` (@595774) and
    //     `bp` (@596402) via `a.LU(new pg(!0), cb)` (@596646) -> `bpb` sets
    //     `Kg`. `ap`/`cp` take start+update (2 frames each); `dp` sets `Kg`
    //     inside `start`.
    //   * `ad.kp` (@1014410) = `super.kp() && this.aHa>30`: the Loader holds
    //     "Loading 100%" for 30 frames AFTER the resources are in.
    // Native loads every asset SYNCHRONOUSLY in `init` (before `boot()`), so
    // at the first splash frame `oi.kp()` is already true and `V0()`==100:
    // the JS-exact kd==0 result is a single frame showing 95%. There is no
    // async I/O, no XHR, and no callback queue to reproduce the real wait, so
    // the port substitutes a fixed `kPreloadRampFrames` 0->95 ramp for phase 0
    // and one Ev step per frame for phase 1. The per-step PERCENT VALUES are
    // JS-exact (`gMa`); only the timing of the 0->95 phase is substituted. The
    // Ev module SIDE EFFECTS (ApplicationStart/SessionStart ordering) are NOT
    // timing-dependent and are fired JS-exact in `boot()` below.
    //   - the `ad` view `tr` art (id 816/817, L1867-1868) IS drawn below
    //     (loader branch); the Preloader `Tk` branch is the `!loader` path.
    const bool loader = force_loader || boot_splash_frames_ <= kBootLoaderFrames;
    sf2::render::Camera ui_cam;
    ui_cam.center_x = static_cast<float>(view_w_) * 0.5f;
    ui_cam.center_y = static_cast<float>(view_h_) * 0.5f;
    ui_cam.zoom = 1.0f;
    ui_cam.view_w = static_cast<float>(view_w_);
    ui_cam.view_h = static_cast<float>(view_h_);
    ui_cam.arena_h = ui_cam.view_h;
    ui_cam.arena_floor = 0.0f;
    ui_cam.arena_center_x = ui_cam.center_x;

    // JS `ad` clears the frame to black (L1969: `Ha.yT(new H(0,0,0,1))`);
    // the Preloader draws its splash over the same black base. This also
    // hides the Dojo that is already pushed underneath the overlay.
    {
        sf2::scene::Sprite cover;
        cover.solid = true;
        cover.color_r = 0.0f;
        cover.color_g = 0.0f;
        cover.color_b = 0.0f;
        cover.color_a = 1.0f;
        cover.frame_w = static_cast<float>(view_w_);
        cover.frame_h = static_cast<float>(view_h_);
        cover.transform.set_pos(ui_cam.center_x, ui_cam.center_y);
        renderer_->draw_sprite(cover, ui_cam);
    }

    // `Tk` (L87-90) splash layout. `gG`=E.get(279) is the full-screen fill
    // (already covered by the black base above); `mG`=E.get(278) cast,
    // `ly`=E.get(275) logo, `qe`=E.get(274) scroll, `Jo`=E.get(276) text.
    // `Jo` position/scale is computed here and used by the text draw below.
    float jo_cx = ui_cam.center_x;
    float jo_cy = ui_cam.center_y + static_cast<float>(view_h_) * 0.25f;
    float jo_scale = 1.0f;
    // [FIX preloader text] Height of the wooden plank, so the "Loading NN%" line
    // can be centred ON it (the JS `Jo` node is as tall as the scroll).
    float jo_scroll_h = 0.0f;
    const float W = static_cast<float>(view_w_);
    const float H = static_cast<float>(view_h_);
    const float lc = W / H;  // N.lc
    // Centred textured-quad helper. `flip_x` mirrors the quad (negative
    // scale on the render quad — the same `scale_x = -scale_x` idiom the
    // location renderer uses for `Hr()`-flipped images).
    const auto draw_tex = [&](const char* alias, unsigned int tex, int tw, int th, float cxp,
                              float cyp, float dw, float dh, bool flip_x = false) {
        if (tex == 0 || tw <= 0 || th <= 0) return;
        sf2::scene::Sprite s;
        s.texture_name = alias;
        s.frame_x = 0.0f;
        s.frame_y = 0.0f;
        s.frame_w = static_cast<float>(tw);
        s.frame_h = static_cast<float>(th);
        s.tex_w = static_cast<float>(tw);
        s.tex_h = static_cast<float>(th);
        s.solid = false;
        s.transform.set_pos(cxp, cyp);
        s.transform.set_scale((flip_x ? -1.0f : 1.0f) * dw / static_cast<float>(tw),
                              dh / static_cast<float>(th));
        renderer_->draw_sprite(s, ui_cam);
    };
    if (!loader) {
        // `gG` (E.get(279)): the full-screen fill, stretched over the view.
        draw_tex("splash_bg", splash_bg_tex_, splash_bg_w_, splash_bg_h_, ui_cam.center_x,
                 ui_cam.center_y, static_cast<float>(view_w_), static_cast<float>(view_h_));
        // `ly` (logo) L89: width `min(W,H)*fac` (`c<1 ? .9+... : .7-.2*(lc1-1)`),
        // top-centre `C(W/2)`, `D(ly.qa()*.25)` (`c<.6` portrait branch).
        const float lc_hi = std::clamp(lc, 1.0f, 2.0f);
        const float ly_fac =
            lc < 1.0f ? 0.9f + (std::clamp(lc, 0.5f, 1.0f) - 0.5f) / 0.5f * -0.2f
                      : 0.7f - 0.2f * (lc_hi - 1.0f);
        if (splash_logo_tex_ != 0 && splash_logo_w_ > 0) {
            const float lw = std::min(W, H) * ly_fac;
            const float lh = lw * static_cast<float>(splash_logo_h_) /
                             static_cast<float>(splash_logo_w_);
            float ly_top = lh * 0.25f;
            if (lc < 0.6f) {
                const float lc_lo = std::clamp(lc, 0.5f, 0.6f);
                ly_top = lh + (lc_lo - 0.5f) / 0.1f * (0.0f - lh);
            }
            draw_tex("splash_logo", splash_logo_tex_, splash_logo_w_, splash_logo_h_,
                     W * 0.5f, ly_top + lh * 0.5f, lw, lh);
        }
        // `mG` (cast) L89: width `W*fac`, `D(H)` bottom, `C(W/2)` (anchor
        // bottom-centre, `ik(.5,1)`/`Rn(.5,1)` L87).
        const float cast_fac =
            lc < 1.0f ? 2.2f + (std::clamp(lc, 0.5f, 1.0f) - 0.5f) / 0.5f * -1.2f
                      : 1.0f - 0.5f * (lc_hi - 1.0f);
        const float cast_w = W * cast_fac;
        const float cast_h =
            splash_cast_w_ > 0
                ? cast_w * static_cast<float>(splash_cast_h_) / static_cast<float>(splash_cast_w_)
                : 0.0f;
        draw_tex("splash_cast", splash_cast_tex_, splash_cast_w_, splash_cast_h_, W * 0.5f,
                 H - cast_h * 0.5f, cast_w, cast_h);
        // `qe` (scroll) L89-90: `C(W/2)`, `D(mG.ra)` (cast bottom), width
        // `c<1 ? W*.5 : H*.4`, then shifted up by `H*.15`.
        const float scroll_w = lc < 1.0f ? W * 0.5f : H * 0.4f;
        const float scroll_h =
            splash_scroll_w_ > 0 ? scroll_w * static_cast<float>(splash_scroll_h_) /
                                       static_cast<float>(splash_scroll_w_)
                                 : 0.0f;
        const float scroll_top = H - H * 0.15f;
        draw_tex("splash_scroll", splash_scroll_tex_, splash_scroll_w_, splash_scroll_h_,
                 W * 0.5f, scroll_top + scroll_h * 0.5f, scroll_w, scroll_h);
        // `Jo` (text) L90: `Fa(qe.za()*.75, qe.qa())`, `ua(a*.4)`, `C(qe.ya)`
        // (scroll left), `D(qe.ra)` (scroll bottom), `Ia(128)` centre.
        if (splash_loading_font_ != nullptr && scroll_h > 0.0f) {
            const int eF = splash_loading_font_->size > 0 ? splash_loading_font_->size : 100;
            // JS `Tk.aa` L90 `Jo.ua(qe.qa()*.4)` -> `ea.ua` (L1711) multiplies
            // by `ea.a1` (ja/ko/ru 0.8, else 1 — L65/L1931/L2484); `Qh.print`
            // L1631 divides by `charset.eF`.
            jo_scale = (scroll_h * 0.4f * ui_text_scale()) / static_cast<float>(eF);
            jo_scroll_h = scroll_h;
            // [FIX loader text "не по центру" — player report, 3rd time] The JS
            // `Jo` node is `Fa(za*.75, qa)` anchored at the scroll's LEFT edge, so
            // its centre lands at 37.5 % of the plank and the line reads
            // left-shifted inside the wooden plate (the player's screenshot shows
            // the ink hugging the left third). Centre it on the PLANK, which is
            // itself centred on the screen (`draw_tex` at `W*0.5`).
            jo_cx = W * 0.5f;
            jo_cy = scroll_top + scroll_h;
        }
    }

    if (loader) {
        // JS `ad` (Loader, L1969) renders through its view class `tr`
        // (L1867-1868) — a DIFFERENT view from the Preloader's `Tk`. `ef`
        // (L1867) draws a black base + `Qa` (two tiled `E.get(817)` =
        // `loader/bg.jpg`, the second `Hr(true)` mirrored); `tr` adds
        // `pE = E.get(816)` = `loader/logo.png` and the `info` text node.
        // `ad.Ea` (L1969) writes literally "Loading 100%".
        //
        // `ef.layout` (L1867): `node.la(min(1024, N.Eha) / (oea()*1.1))`, the
        // node centred on the safe rect (`N.rect` centre = W/2, H/2); `oea()`
        // = `tr.pE.fa.x` (the logo source width), `N.Eha = min(W, H)`.
        // `tr.aa` (L1868): `a = (1.2 + ((clamp(lc,.4,1)-.4)/.6*-1)) * pE.fa.y`
        // shifts BOTH `pE` and `Qa` up by `a` node-local (`pE.D(-a)`,
        // `Qa.D(-a)`).
        const float logo_sw =
            loader_logo_w_ > 0 ? static_cast<float>(loader_logo_w_) : 1024.0f;
        const float logo_sh =
            loader_logo_h_ > 0 ? static_cast<float>(loader_logo_h_) : 300.0f;
        const float node_scale = std::min(1024.0f, std::min(W, H)) / (logo_sw * 1.1f);
        const float a_off =
            (1.2f + ((std::clamp(lc, 0.4f, 1.0f) - 0.4f) / 0.6f) * -1.0f) * logo_sh;
        const float node_cx = W * 0.5f;
        const float node_cy = H * 0.5f;
        const float art_cy = node_cy - a_off * node_scale;
        // `ef.layout`: `Qa.Rh(min(2, W/oYa/node.Eb))` = x scale, and
        // `Qa.mj(b + (1-lc)*.75)` = y scale (b = W/oYa/node.Eb); `oYa` = the
        // pair width = 2 * the bg source width.
        const float oYa =
            (loader_bg_w_ > 0 ? static_cast<float>(loader_bg_w_) : 512.0f) * 2.0f;
        const float b_rep = node_scale > 0.0f ? W / oYa / node_scale : 1.0f;
        const float qa_sx = std::min(2.0f, b_rep);
        const float qa_sy = b_rep + (1.0f - lc) * 0.75f;
        if (loader_bg_tex_ != 0 && loader_bg_w_ > 0 && loader_bg_h_ > 0) {
            const float dw = static_cast<float>(loader_bg_w_) * qa_sx * node_scale;
            const float dh = static_cast<float>(loader_bg_h_) * qa_sy * node_scale;
            // Left half = `a` (normal); right half = `b` (`Hr(true)` mirror).
            draw_tex("loader_bg", loader_bg_tex_, loader_bg_w_, loader_bg_h_,
                     node_cx - dw * 0.5f, art_cy, dw, dh, false);
            draw_tex("loader_bg", loader_bg_tex_, loader_bg_w_, loader_bg_h_,
                     node_cx + dw * 0.5f, art_cy, dw, dh, true);
        }
        if (loader_logo_tex_ != 0 && loader_logo_w_ > 0 && loader_logo_h_ > 0) {
            draw_tex("loader_logo", loader_logo_tex_, loader_logo_w_, loader_logo_h_, node_cx,
                     art_cy, static_cast<float>(loader_logo_w_) * node_scale,
                     static_cast<float>(loader_logo_h_) * node_scale, false);
        }
        // `tr.info` (L1867-1868): font `E.Na()` = `E.get(264,16)` =
        // `ui/font{lang}` (the port's menu font), colour `Na.cd(13743222)` =
        // (209,180,118) (`Na.cd(a)` = `((a>>16&255)/255,(a>>8&255)/255,
        // (a&255)/255)` L742717; 13743222 = 0xD1B476), centred at
        // `pE.ra + pE.qa()*.75` (node-local, scaled by the parent node). The
        // whole node scale applies.
        if (menu_font_ != nullptr && font_tex_ != 0) {
            const std::string text = "Loading 100%";
            // `tr.info`: JS `D(pE.ra + pE.qa()*.75)` places the text's BOTTOM
            // on that line (`ea.D` sets the baseline of the label), so the
            // block hangs ABOVE the logo's 75% mark. Centring it (`-th*0.5`)
            // drew it one half-line LOWER than the oracle: measured on the
            // fidelity captures (`loader.png`, gold ink rows) the port's text
            // sat at y 455..491 against the oracle's 442..477, i.e. +13 px.
            const float info_cy = node_cy + (-a_off + logo_sh * 0.75f) * node_scale;
            const float scale = node_scale;
            const float tw = measure_text(*menu_font_, text, scale);
            const float th = sf2::data::measure_text_height_utf8(*menu_font_, text, scale);
            // [FIX loader text position — measured twice] Placing the block's
            // BOTTOM on `pE.ra + pE.qa()*.75` was right in principle but the
            // port then sat 6 px HIGH: gold-ink rows measured on the fresh
            // `loader.png` are port 436..483 against the oracle's 442..488, so
            // this adds back the 6 px difference (the earlier +13 px shift from
            // `-th*0.5` overshot by exactly this).
            constexpr float kLoaderTextNudge = 6.0f;
            draw_text_with_font(*menu_font_, font_tex_, node_cx - tw * 0.5f,
                                info_cy - th + kLoaderTextNudge, text, scale,
                                209.0f / 255.0f, 180.0f / 255.0f, 118.0f / 255.0f);
        }
        return;
    }
    if (splash_loading_font_ == nullptr || splash_loading_tex_ == 0) {
        return;
    }
    char buf[64];
    {
        // JS `Tk.n5` (L88): "<word> <n>%". `n` is `Rg.gMa`'s value: the 0->95
        // asset ramp then the `Ev` module ramp 95,96,97,98,99,100.
        const int pct = boot_progress_pct();
        std::snprintf(buf, sizeof(buf), "%s %d%%", loading_word(lang_), pct);
    }
    // `Jo` (L90): `ua(qe.qa()*.4)` centred on the scroll node. Colour
    // `Tk` ctor `this.Jo.La(Z.sc)` (L87, offset 43476): `Z.sc` (L1274717) =
    // `new H(.1843137254901961,.1450980392156863,.10588235294117647,1)` — the
    // same dark-brown UI text colour as the settings dialog, NOT white.
    const float w = measure_text(*splash_loading_font_, buf, jo_scale);
    const float lh = std::max(
        1.0f, static_cast<float>(splash_loading_font_->line_height) * jo_scale);
    // [FIX preloader text — second player screenshot, 21.11] The text must sit in
    // the MIDDLE of the wooden plank: "надпись загрузки всё ещё не по центру
    // плашки". `jo_cy` is the scroll's BOTTOM edge (`scroll_top + scroll_h`), the
    // plank spans `scroll_h` above it, so the centred line is half a plank up from
    // that edge (the JS `Jo` node is `Fa(za*.75, qa)` — as TALL as the scroll, its
    // text centred inside it).
    draw_text_with_font(*splash_loading_font_, splash_loading_tex_, jo_cx - w * 0.5f,
                        jo_cy - jo_scroll_h * 0.5f - lh * 0.5f, buf, jo_scale,
                        0.1843137254901961f, 0.1450980392156863f,
                        0.10588235294117647f);
}

bool App::draw_ef_backdrop(float alpha, bool with_logo, bool cover) {
    // JS `ef` ctor (L2301193): `Fc.Ed(-16777216, this.node.L)` (an OPAQUE black
    // fill) + `this.Qa = new Ea(...)` holding TWO `R.$ E.get(817)`
    // (`loader/bg.jpg`) sprites, the second `Hr(true)` (mirrored), laid out by
    // `ef.layout` (`Qa.Rh(min(2, W/oYa/Eb))`, `Qa.mj(...)`). The LOADER (`ad`)
    // and the ACT/TITLE screen (`Rd extends ef`) share this: `Rd`'s ctor runs
    // `ef`'s, so the act title in the shipped game sits on the TILED loading
    // backdrop, not on a bare black screen (the reported "the act text appears
    // on a black background, no background texture").
    if (alpha <= 0.0f) return false;
    sf2::render::Camera cam;
    cam.center_x = static_cast<float>(view_w_) * 0.5f;
    cam.center_y = static_cast<float>(view_h_) * 0.5f;
    cam.zoom = 1.0f;
    cam.view_w = static_cast<float>(view_w_);
    cam.view_h = static_cast<float>(view_h_);
    cam.arena_h = static_cast<float>(view_h_);
    cam.arena_floor = 0.0f;
    cam.arena_center_x = static_cast<float>(view_w_) * 0.5f;
    const float W = static_cast<float>(view_w_);
    const float H = static_cast<float>(view_h_);
    const float lc = W / H;
    // NOTE: the opaque black fill that JS `Fc.Ed(-16777216,...)` puts under the
    // art is drawn by the CALLER (`draw_quest_modal`) through the plain
    // triangle path: a solid sprite here did not cover the screen (measured on
    // `--act-probe`: the tiled band appeared over the live dojo instead of on
    // black), because the solid path is not the full-screen fill the JS
    // `Fc.Ed` quad is.
    const float logo_sw =
        loader_logo_w_ > 0 ? static_cast<float>(loader_logo_w_) : 1024.0f;
    const float logo_sh =
        loader_logo_h_ > 0 ? static_cast<float>(loader_logo_h_) : 300.0f;
    const float node_scale = std::min(1024.0f, std::min(W, H)) / (logo_sw * 1.1f);
    const float a_off =
        (1.2f + ((std::clamp(lc, 0.4f, 1.0f) - 0.4f) / 0.6f) * -1.0f) * logo_sh;
    const float node_cx = W * 0.5f;
    const float node_cy = H * 0.5f;
    const float art_cy = node_cy - a_off * node_scale;
    const float oYa =
        (loader_bg_w_ > 0 ? static_cast<float>(loader_bg_w_) : 512.0f) * 2.0f;
    const float b_rep = node_scale > 0.0f ? W / oYa / node_scale : 1.0f;
    const float qa_sx = std::min(2.0f, b_rep);
    const float qa_sy = b_rep + (1.0f - lc) * 0.75f;
    bool drew = false;
    // The sprite push used by BOTH tiled halves (JS `R.$` on `E.get(817)` with
    // the second `Hr(true)`), same convention as `draw_boot_splash`'s lambda.
    auto push = [&](const char* alias, unsigned int tex, int tw, int th, float cxp,
                    float cyp, float dw, float dh, bool flip_x) {
        if (tex == 0 || tw <= 0 || th <= 0) return;
        sf2::scene::Sprite s;
        s.texture_name = alias;
        s.frame_x = 0.0f;
        s.frame_y = 0.0f;
        s.frame_w = static_cast<float>(tw);
        s.frame_h = static_cast<float>(th);
        s.tex_w = static_cast<float>(tw);
        s.tex_h = static_cast<float>(th);
        s.solid = false;
        s.color_a = alpha;
        s.transform.set_pos(cxp, cyp);
        s.transform.set_scale((flip_x ? -1.0f : 1.0f) * dw / static_cast<float>(tw),
                              dh / static_cast<float>(th));
        renderer_->draw_sprite(s, cam);
    };
    if (loader_bg_tex_ != 0 && loader_bg_w_ > 0 && loader_bg_h_ > 0 && cover) {
        // [FIX act backdrop] full-screen cover: two halves of (W/2, H)
        push("loader_bg", loader_bg_tex_, loader_bg_w_, loader_bg_h_,
             node_cx - W * 0.25f, node_cy, W * 0.5f, H, false);
        push("loader_bg", loader_bg_tex_, loader_bg_w_, loader_bg_h_,
             node_cx + W * 0.25f, node_cy, W * 0.5f, H, true);
        drew = true;
    }
    if (loader_bg_tex_ != 0 && loader_bg_w_ > 0 && loader_bg_h_ > 0 && !cover) {
        const float dw = static_cast<float>(loader_bg_w_) * qa_sx * node_scale;
        const float dh = static_cast<float>(loader_bg_h_) * qa_sy * node_scale;
        // Left half normal, right half mirrored (`Hr(true)`).
        push("loader_bg", loader_bg_tex_, loader_bg_w_, loader_bg_h_,
             node_cx - dw * 0.5f, art_cy, dw, dh, false);
        push("loader_bg", loader_bg_tex_, loader_bg_w_, loader_bg_h_,
             node_cx + dw * 0.5f, art_cy, dw, dh, true);
        drew = true;
    }
    if (with_logo && loader_logo_tex_ != 0 && loader_logo_w_ > 0 &&
        loader_logo_h_ > 0) {
        push("loader_logo", loader_logo_tex_, loader_logo_w_, loader_logo_h_, node_cx,
             art_cy, static_cast<float>(loader_logo_w_) * node_scale,
             static_cast<float>(loader_logo_h_) * node_scale, false);
        drew = true;
    }
    return drew;
}

void App::run_one_frame() {
    glfwPollEvents();

    // Auto-click BEFORE poll_input: inject_click arms a pending click whose
    // pressed edge fires on the FIRST poll (steps == 3). Injection after
    // poll_input missed that edge — the first poll saw steps already
    // decremented to 2, so `pressed` never became true and the injected
    // click was a silent no-op. Stage 0: click the FIGHT button on the
    // boot screen (the Dojo home — its FIGHT button starts the training
    // fight). Stage 1 (after the map is up): click the Training node.
    // [debug] `SF2_CLICK_AT="x,y"` injects one tap at frame 90 (after the
    // shell is up) - the probe hook for HUD hit tests.
    static const int click_frame = []() {
        const char* f = std::getenv("SF2_CLICK_FRAME");
        return f != nullptr ? std::atoi(f) : 90;
    }();
    if (frame_count_ == click_frame) {
        if (const char* ca = std::getenv("SF2_CLICK_AT")) {
            double cx = 0.0, cy = 0.0;
            if (std::sscanf(ca, "%lf,%lf", &cx, &cy) == 2) {
                inject_click(cx, cy);
                std::fprintf(stdout, "[debug] click injected at %.1f,%.1f\n",
                             cx, cy);
                std::fflush(stdout);
            }
        }
    }
    // [debug] SF2_SHOT_SCREEN="id:path.png" captures the first frame the given
    // screen is up (robust against the uncapped present rate).
    if (const char* ss = std::getenv("SF2_SHOT_SCREEN")) {
        static bool done = false;
        static int seen_at = -1;
        int sid = -1;
        char spath[512] = {0};
        if (!done && std::sscanf(ss, "%d:%511s", &sid, spath) == 2 &&
            screens_ != nullptr &&
            static_cast<int>(screens_->current_id()) == sid) {
            if (seen_at < 0) seen_at = frame_count_;
            static const int delay = []() {
                const char* d = std::getenv("SF2_SHOT_DELAY");
                return d != nullptr ? std::atoi(d) : 40;
            }();
            if (frame_count_ >= seen_at + delay) {  // let it render first
                done = true;
                capture_png(spath);
                std::fprintf(stdout, "[debug] shot %s (screen %d, frame %d)\n",
                             spath, sid, frame_count_);
                std::fflush(stdout);
            }
        }
    }
    // [debug] SF2_SHOT_AT="frame:path.png" captures one frame (the probe hook
    // for UI screenshots at a known beat).
    if (const char* sa = std::getenv("SF2_SHOT_AT")) {
        int sf = -1;
        char spath[512] = {0};
        if (std::sscanf(sa, "%d:%511s", &sf, spath) == 2 && sf == frame_count_) {
            capture_png(spath);
            std::fprintf(stdout, "[debug] shot %s at frame %d\n", spath, sf);
            std::fflush(stdout);
        }
    }
    // [debug] SF2_CLICK_AT2="x,y" + SF2_CLICK_FRAME2=N: a second injected tap
    // (e.g. expand the nav, then press SHOP).
    if (const char* ca2 = std::getenv("SF2_CLICK_AT2")) {
        static const int f2 = []() {
            const char* v = std::getenv("SF2_CLICK_FRAME2");
            return v != nullptr ? std::atoi(v) : 200;
        }();
        if (frame_count_ == f2) {
            double cx = 0.0, cy = 0.0;
            if (std::sscanf(ca2, "%lf,%lf", &cx, &cy) == 2) {
                inject_click(cx, cy);
                std::fprintf(stdout, "[debug] click2 injected at %.1f,%.1f\n", cx, cy);
                std::fflush(stdout);
            }
        }
    }
    // [debug] `SF2_KEY_AT="<glfw_key>:<frame>"`: one injected key PRESS at the
    // given frame through the real `inject_key` path (Esc 256 pauses a fight).
    if (const char* ka = std::getenv("SF2_KEY_AT")) {
        int kk = -1, kf = -1;
        if (std::sscanf(ka, "%d:%d", &kk, &kf) == 2 && frame_count_ == kf) {
            inject_key(kk, true);
            std::fprintf(stdout, "[debug] key %d injected at frame %d\n", kk, kf);
            std::fflush(stdout);
        }
    }
    // [debug] `SF2_CLICK_AT3="x,y"` + `SF2_CLICK_FRAME3=N`: a third injected tap
    // (nav -> screen -> in-screen tab, e.g. the profile tabs).
    if (const char* ca3 = std::getenv("SF2_CLICK_AT3")) {
        static const int f3 = []() {
            const char* v = std::getenv("SF2_CLICK_FRAME3");
            return v != nullptr ? std::atoi(v) : 300;
        }();
        if (frame_count_ == f3) {
            double cx = 0.0, cy = 0.0;
            if (std::sscanf(ca3, "%lf,%lf", &cx, &cy) == 2) {
                inject_click(cx, cy);
                std::fprintf(stdout, "[debug] click3 injected at %.1f,%.1f\n", cx, cy);
                std::fflush(stdout);
            }
        }
    }
    // [debug] SF2_KEY_PROBE="1234" presses those digits once at the click
    // frame, through the real inject_key path (overlay first).
    if (frame_count_ == click_frame) {
        if (const char* kp = std::getenv("SF2_KEY_PROBE")) {
            for (const char* q = kp; *q != '\0'; ++q) {
                if (*q >= '0' && *q <= '9') {
                    inject_key(GLFW_KEY_0 + (*q - '0'), true);
                }
            }
        }
    }
    if (auto_click_) {
        if (auto_click_stage_ == 0 && frame_count_ == 30) {
            inject_click(view_w_ * 0.28, view_h_ * 0.72);
            auto_click_stage_ = 1;
        } else if (auto_click_stage_ == 1 && frame_count_ == 60 &&
                   screens_->current_id() == kScreenMap) {
            // Training node at (view_w/2 + 158, view_h/2 - 145).
            inject_click(view_w_ / 2.0 + 158.0, view_h_ / 2.0 - 145.0);
            auto_click_stage_ = 2;
        }
    }

    poll_input();

    const double now = glfwGetTime();
    double dt = now - last_time_;
    last_time_ = now;
    // JS `Pg.xeb` L1638: `this.time += a` — the game clock (`p.Dc`) advances by
    // the REAL frame delta, UNCLAMPED; only the simulation step is clamped to
    // 0.25 s (L1642-1644 `b.Gy > .25 && (b.Gy = .25)`). The port added the
    // clamped fixed step inside `update_fixed`, so a stalled frame lost the
    // excess and `p.Dc` drifted behind wall (measured `[clock] ... drift 3 s`).
    {
        const double raw_dt = dt;
        static bool clock_seeded = false;
        if (!clock_seeded) {
            clock_seeded = true;
            // Base = wall at the FIRST presented frame (JS `N$` is computed when
            // the loop starts), not at save-load: the boot asset load then
            // counts, exactly like `L.K.time` during the loader (the old
            // load-time seed left the clock ~4 s behind wall for the session).
            WarriorSave::live_clock() =
                static_cast<double>(WarriorSave::wall_now());
        } else {
            WarriorSave::live_clock() += raw_dt;
        }
    }
    if (g_clock_stall_pending) {
        g_clock_stall_pending = false;
        std::fprintf(stdout,
                     "[clock] after stall add: live=%.2f wall=%lld drift=%.2f\n",
                     WarriorSave::live_clock(),
                     static_cast<long long>(WarriorSave::wall_now()),
                     static_cast<double>(WarriorSave::wall_now()) -
                         WarriorSave::live_clock());
        std::fflush(stdout);
    }
    if (dt > 0.25) dt = 0.25;
    if (headless_frames_ > 0 || single_fixed_step_) {
        // Headless runs uncapped: force one fixed step per frame so the
        // screen flow (menu -> map -> node) advances deterministically.
        // `single_fixed_step_` gives interactive probes the same one-step-per-
        // frame clock without switching quest modals to headless auto-drain.
        acc_ = kFixedDt;
    } else {
        acc_ += dt;
        // A real pointer press edge is latched for THIS present frame only
        // (`poll_input` clears `pointer_.pressed` on the next frame), while
        // the pointer consumers (the on-screen gamepad `update_gamepad_input`
        // and every screen's `update_impl`) sample it at the fixed 60 Hz step.
        // With vsync off (`glfwSwapInterval(0)`) the present rate is far above
        // 60 Hz, so most fixed ticks have no accumulator credit and the click
        // edge is dropped before any consumer sees it (measured: 5/60 clicks).
        // Run one fixed step on the edge frame so the JS `Hk` mouse-event
        // dispatch is never lost (JS: `Hk` mousedown -> `DGa` -> handlers).
        if (pointer_.pressed && acc_ < kFixedDt) acc_ = kFixedDt;
    }

    const double t_upd0 = glfwGetTime();
    int steps_now = 0;
    while (acc_ >= kFixedDt) {
        ++steps_now;
        update_fixed(static_cast<float>(kFixedDt));
        if (injected_click_pending_ && --injected_click_steps_ <= 0) {
            injected_click_pending_ = false;
            std::fprintf(stdout, "[input] click consumed after %d steps\n",
                         injected_click_steps_ + 1);
        }
        acc_ -= kFixedDt;
        ++fixed_steps_;
    }
    const double t_upd1 = glfwGetTime();
    if (!no_render_env()) render_frame();
    const double t_rend1 = glfwGetTime();
    perf_cpu_sample(t_rend1);
    perf_commit(dt, (t_upd1 - t_upd0) * 1000.0, (t_rend1 - t_upd1) * 1000.0,
                steps_now, perf_stage_name(screens_.get()),
                headless_frames_ == 0);
    ++frame_count_;
}

void App::run(int headless_frames, bool auto_click) {
    headless_frames_ = headless_frames;
    auto_click_ = auto_click;
    last_time_ = glfwGetTime();

    while (!glfwWindowShouldClose(renderer_->window())) {
        run_one_frame();

        if (headless_frames_ > 0 && frame_count_ >= headless_frames_) {
            break;
        }
    }
}

void App::shutdown() {
    // [Phase A3] Stop the SFX engine (logs the played counters — the
    // headless verification proof).
    sf2::audio::AudioEngine::instance().shutdown();
    screens_.reset();
    fight_assets_.reset();
    save_.reset();
    dojo_sprite_.reset();
    menu_font_.reset();
    splash_loading_font_.reset();
    digits_font_.reset();
    round_font_.reset();
    if (renderer_) {
        renderer_->shutdown();
        renderer_.reset();
    }
}

bool App::capture_png(const std::string& path) {
    // The render path swaps buffers (end_frame); the just-presented frame
    // lives in GL_FRONT. gl_capture_png reads GL_BACK by default (the
    // previous frame), so flip the read buffer first.
    sf2::render::gl_read_buffer_front(renderer_->window());
    const bool ok = sf2::render::gl_capture_png(renderer_->window(), path);
    sf2::render::gl_read_buffer_back(renderer_->window());
    return ok;
}

void App::dispatch_polled_key(int glfw_key, bool down) {
    // The windowed poll loop's single edge. The JS dispatches the keyboard
    // through the global level/queue (`od.aa` L61716-61728 closes the open
    // modal on 156), not through the mounted screen, so this MUST be the same
    // entry `inject_key` provides to the harness/pad injection.
    inject_key(glfw_key, down);
}

void App::inject_key(int glfw_key, bool down) {
    // [debug overlay] Digits toggle panels (windowed only: the harness probes
    // and captures must not flip them).
    if (down && !headless() && glfw_key >= 48 && glfw_key <= 57 &&
        sf2::app::DebugOverlay::get().handle_key(glfw_key)) {
        return;
    }
    // JS `od.aa` L61719: the Escape/back key (156) closes the top quest modal
    // unless `IgnoreBack` is set. It owns the key before the screen sees it
    // (the modal is global, `Wb`).
    if (down && glfw_key == 256 && quest_engine_ != nullptr &&
        quest_engine_->escape_close_dialog(*this)) {
        return;
    }
    // JS `Od.aa` L62948: Space presses the open `Od` dialog's RIGHT plate
    // (`this.Rb.active && ... Db(32) && this.Rb.pa.Z(this.Rb.ee)`).
    if (down && glfw_key == 32 && quest_engine_ != nullptr &&
        quest_engine_->space_press_dialog(*this)) {
        return;
    }
    if (screens_ != nullptr && screens_->top() != nullptr) {
        screens_->top()->on_key(glfw_key, down);
    }
}

void App::register_atlas_frame(const sf2::data::atlas_frame& fr, int tex_w, int tex_h, unsigned int gl_tex) {
    AtlasEntry e;
    e.frame = fr;
    e.tex_w = tex_w;
    e.tex_h = tex_h;
    e.gl_tex = gl_tex;
    atlas_cache_[fr.name] = std::move(e);
    renderer_->texture_alias(fr.name, gl_tex);
}

bool App::get_atlas_frame(const std::string& name, sf2::data::atlas_frame* out, int* tex_w, int* tex_h, unsigned int* gl_tex) const {
    auto it = atlas_cache_.find(name);
    if (it == atlas_cache_.end()) return false;
    if (out) *out = it->second.frame;
    if (tex_w) *tex_w = it->second.tex_w;
    if (tex_h) *tex_h = it->second.tex_h;
    if (gl_tex) *gl_tex = it->second.gl_tex;
    return true;
}

bool App::draw_atlas_frame(const std::string& name, float cx, float cy, float scale, float alpha) {
    sf2::data::atlas_frame fr;
    int tw = 0, th = 0;
    unsigned int gl = 0;
    if (!get_atlas_frame(name, &fr, &tw, &th, &gl)) return false;
    sf2::scene::Sprite s;
    s.texture_name = name;
    s.frame_x = static_cast<float>(fr.x);
    s.frame_y = static_cast<float>(fr.y);
    s.frame_w = static_cast<float>(fr.w);
    s.frame_h = static_cast<float>(fr.h);
    s.tex_w = static_cast<float>(tw);
    s.tex_h = static_cast<float>(th);
    s.solid = false;
    s.color_a = alpha;
    // Rotated packing (JS le.frame.dL, bk L1765 / Cq L1561): the renderer
    // un-rotates UVs; quad keeps stored dims (no w/h swap — TLa keeps Nc).
    s.rotated = fr.rotated;
    s.transform.set_pos(cx, cy);
    s.transform.set_scale(scale, scale);
    // UI is screen-space: use an identity camera (world == screen)
    sf2::render::Camera ui_cam;
    ui_cam.center_x = view_w_ * 0.5f;
    ui_cam.center_y = view_h_ * 0.5f;
    ui_cam.zoom = 1.0f;
    ui_cam.view_w = static_cast<float>(view_w_);
    ui_cam.view_h = static_cast<float>(view_h_);
    ui_cam.arena_h = ui_cam.view_h;
    ui_cam.arena_floor = 0.0f;
    ui_cam.arena_center_x = ui_cam.center_x;
    renderer_->draw_sprite(s, ui_cam);
    return true;
}

bool App::draw_atlas_rect(const std::string& name, float x, float y, float w, float h,
                          float alpha) {
    sf2::data::atlas_frame fr;
    int tw = 0, th = 0;
    unsigned int gl = 0;
    if (!get_atlas_frame(name, &fr, &tw, &th, &gl)) return false;
    sf2::scene::Sprite s;
    s.texture_name = name;
    s.frame_x = static_cast<float>(fr.x);
    s.frame_y = static_cast<float>(fr.y);
    s.frame_w = static_cast<float>(fr.w);
    s.frame_h = static_cast<float>(fr.h);
    s.tex_w = static_cast<float>(tw);
    s.tex_h = static_cast<float>(th);
    s.solid = false;
    s.color_a = alpha;
    // Rotated packing (JS le.frame.dL, bk L1765 / Cq L1561): the renderer
    // un-rotates UVs; quad keeps stored dims (no w/h swap — TLa keeps Nc).
    s.rotated = fr.rotated;
    // x,y is top-left in view space; Sprite pos is center.
    s.transform.set_pos(x + w * 0.5f, y + h * 0.5f);
    if (fr.w > 0 && fr.h > 0) {
        s.transform.set_scale(w / static_cast<float>(fr.w),
                              h / static_cast<float>(fr.h));
    }
    sf2::render::Camera ui_cam;
    ui_cam.center_x = static_cast<float>(view_w_) * 0.5f;
    ui_cam.center_y = static_cast<float>(view_h_) * 0.5f;
    ui_cam.zoom = 1.0f;
    ui_cam.view_w = static_cast<float>(view_w_);
    ui_cam.view_h = static_cast<float>(view_h_);
    ui_cam.arena_h = ui_cam.view_h;
    ui_cam.arena_floor = 0.0f;
    ui_cam.arena_center_x = ui_cam.center_x;
    renderer_->draw_sprite(s, ui_cam);
    return true;
}

float App::measure_text(const sf2::data::font& font, const std::string& text,
                        float scale) const {
    // UTF-8 aware: .fnt glyph ids are Unicode codepoints (see font.hpp), so
    // decode before lookup. ASCII stays byte-identical.
    return sf2::data::measure_text_utf8(font, text, scale);
}

float App::measure_text_px(const std::string& text, float scale) {
    if (menu_font_ == nullptr) {
        return static_cast<float>(text.size()) * 7.0f * scale;
    }
    return sf2::data::measure_text_utf8(*menu_font_, text, scale);
}

bool App::draw_text_with_font(const sf2::data::font& font, unsigned int tex, float x,
                              float y, const std::string& text, float scale, float r,
                              float g, float b, float a, bool kerned) {
    if (tex == 0) return false;
    // Map font page -> texture name used for lookup: we uploaded as
    // "font-en"/"digits_font"/"round_font"; the sprite system resolves
    // by texture_name alias. Register the page alias on demand.
    std::string tex_name;
    if (tex == font_tex_) tex_name = "font-en";
    else if (tex == settings_font_tex_) tex_name = "settings_font";
    else if (tex == digits_tex_) tex_name = "digits_font";
    else if (tex == round_tex_) tex_name = "round_font";
    else if (tex == splash_loading_tex_) tex_name = "splash_loading";
    else tex_name = "font-en";
    // Ensure renderer knows the alias for the font's page name if it
    // differs (the .fnt page string is e.g. "digits_0.png" vs "digits_font").
    if (!font.page.empty() && font.page != "-") {
        renderer_->texture_alias(font.page, tex);
        // digits_0.png sibling without hash is not in cache; also alias the
        // generic page key.
    }
    // Include hash PNG alias too (digits_0.png etc.)
    float cursor_x = x;
    float cursor_y = y;
    bool any = false;
    // UTF-8 aware: decode each codepoint, then look the glyph up by id (the
    // .fnt id is a Unicode codepoint; see font.hpp). ASCII stays identical.
    for (std::size_t i = 0; i < text.size();) {
        const std::uint32_t id = sf2::data::utf8_next(text, i);
        bool has_next = false;
        std::uint32_t next_id = 0;
        if (kerned && i < text.size()) {
            std::size_t j = i;
            next_id = sf2::data::utf8_next(text, j);
            has_next = true;
        }
        const int kern = has_next ? sf2::data::font_kerning(font, id, next_id) : 0;
        const sf2::data::font_char* glyph = sf2::data::find_glyph(font, id);
        if (glyph == nullptr) continue;
        if (glyph->w == 0 || glyph->h == 0) {
            cursor_x += static_cast<float>(glyph->xadvance + kern) * scale;
            continue;
        }
        sf2::scene::Sprite s;
        s.texture_name = tex_name;
        // Also ensure alias resolution for tex_name
        if (renderer_->texture_lookup(tex_name) == 0) {
            renderer_->texture_alias(tex_name, tex);
        }
        s.frame_x = static_cast<float>(glyph->x);
        s.frame_y = static_cast<float>(glyph->y);
        s.frame_w = static_cast<float>(glyph->w);
        s.frame_h = static_cast<float>(glyph->h);
        s.tex_w = static_cast<float>(font.scale_w);
        s.tex_h = static_cast<float>(font.scale_h);
        s.solid = false;
        s.color_r = r;
        s.color_g = g;
        s.color_b = b;
        s.color_a = a;
        // Glyph quad centered at (cursor + offset + half size)
        s.transform.set_pos(cursor_x + (static_cast<float>(glyph->xoffset) + glyph->w * 0.5f) * scale,
                            cursor_y + (static_cast<float>(glyph->yoffset) + glyph->h * 0.5f) * scale);
        s.transform.set_scale(scale, scale);
        sf2::render::Camera ui_cam;
        ui_cam.center_x = static_cast<float>(view_w_) * 0.5f;
        ui_cam.center_y = static_cast<float>(view_h_) * 0.5f;
        ui_cam.zoom = 1.0f;
        ui_cam.view_w = static_cast<float>(view_w_);
        ui_cam.view_h = static_cast<float>(view_h_);
        ui_cam.arena_h = ui_cam.view_h;
        ui_cam.arena_floor = 0.0f;
        ui_cam.arena_center_x = ui_cam.center_x;
        renderer_->draw_sprite(s, ui_cam);
        cursor_x += static_cast<float>(glyph->xadvance + kern) * scale;
        any = true;
    }
    return any;
}

bool App::draw_text_centered(const sf2::data::font& font, unsigned int tex, float cx,
                             float y, const std::string& text, float scale, float r,
                             float g, float b, float a) {
    const float w = measure_text(font, text, scale);
    return draw_text_with_font(font, tex, cx - w * 0.5f, y, text, scale, r, g, b, a);
}

bool App::draw_text(float x, float y, const std::string& text, float scale, float r, float g,
                    float b) {
    if (menu_font_ == nullptr || font_tex_ == 0) {
        return false;
    }
    return draw_text_with_font(*menu_font_, font_tex_, x, y, text, scale, r, g, b);
}

} // namespace sf2::app

// ===========================================================================
// [debug overlay] Digit-key panels (see `debug_overlay.hpp`).
// ===========================================================================
namespace sf2::app {

DebugOverlay& DebugOverlay::get() {
    static DebugOverlay inst;
    static bool init = false;
    if (!init) {
        init = true;
        // `SF2_DEBUG_PANELS=1236` enables those panels at boot (headless
        // captures, the harness, screenshots for the divergence report).
        const char* env = std::getenv("SF2_DEBUG_PANELS");
        if (env != nullptr) {
            for (const char* p = env; *p != '\0'; ++p) {
                if (*p >= '1' && *p <= '9') {
                    inst.on[static_cast<std::size_t>(*p - '0')] = true;
                }
            }
        }
    }
    return inst;
}

bool DebugOverlay::handle_key(int glfw_key) {
    if (glfw_key < 48 || glfw_key > 57) return false;  // GLFW_KEY_0..9
    const int digit = glfw_key - 48;
    if (digit == 0) {
        clear();
        group.fill(false);
    } else if (digit >= 1 && digit <= 4) {
        // The oracle's nine panels folded into four groups (header comment).
        static const int kGroups[5][4] = {
            {0, 0, 0, 0},  // unused
            {1, 5, 6, 0},  // 1 = AI + damage + fight timing
            {2, 3, 4, 0},  // 2 = quest + collision + physics
            {7, 8, 0, 0},  // 3 = save + screens
            {9, 0, 0, 0},  // 4 = performance
        };
        group[static_cast<std::size_t>(digit)] =
            !group[static_cast<std::size_t>(digit)];
        on.fill(false);
        for (int g = 1; g <= 4; ++g) {
            if (!group[static_cast<std::size_t>(g)]) continue;
            for (int k = 0; k < 4; ++k) {
                const int panel = kGroups[g][k];
                if (panel != 0) on[static_cast<std::size_t>(panel)] = true;
            }
        }
    } else {
        return false;  // 5..9 are folded into the groups above
    }
    std::fprintf(stdout, "[dbg] %s\n", debug_overlay_status());
    std::fflush(stdout);
    return true;
}

const char* debug_overlay_status() {
    static char buf[64];
    const DebugOverlay& d = DebugOverlay::get();
    char* p = buf;
    for (int i = 1; i <= 4; ++i) {
        *p++ = d.group[static_cast<std::size_t>(i)]
                   ? static_cast<char>('0' + i)
                   : '.';
    }
    *p = '\0';
    return buf;
}

namespace {

// --- debug overlay layout ---------------------------------------------------
// Panels are laid out in four anchored flows (left, right, bottom-left,
// bottom-right) and NEVER share pixels: each flow starts where the previous
// panel in that flow ended, and a bottom-anchored panel is pushed DOWN if its
// flow already reaches that far. Every panel also gets its own translucent
// plate + 1px border, so neighbouring panels stay visually separate even when
// they touch.
constexpr float kDbgScale = 0.30f;
constexpr float kDbgLineH = 18.0f;
constexpr float kDbgPad = 4.0f;
constexpr float kDbgGap = 5.0f;
constexpr float kDbgEdge = 8.0f;

struct DbgLine {
    std::string text;
    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
};

struct DbgPanel {
    std::vector<DbgLine> rows;
    float width = 0.0f;

    void add(App& app, const std::string& text, float r, float g, float b) {
        rows.push_back(DbgLine{text, r, g, b});
        const float w = app.measure_text_px(text, kDbgScale);
        if (w > width) width = w;
    }
    void title(App& app, const std::string& text, float r, float g, float b) {
        rows.push_back(DbgLine{text, r, g, b});
        const float w = app.measure_text_px(text, kDbgScale);
        if (w > width) width = w;
    }
    float height() const {
        return static_cast<float>(rows.size()) * kDbgLineH + kDbgPad * 2.0f;
    }
    float box_w() const { return width + kDbgPad * 2.0f; }
};

// Draws one panel with its plate; returns the panel's bottom y (for the flow).
float dbg_panel(App& app, const DbgPanel& p, float x, float y) {
    const float w = p.box_w();
    const float h = p.height();
    const float verts[12] = {x,     y,     x + w, y,     x,     y + h,
                             x + w, y,     x + w, y + h, x,     y + h};
    app.renderer().draw_triangles(verts, 6, 0.02f, 0.02f, 0.03f, 0.74f);
    // 1px border (top + bottom + left + right).
    const float top[12] = {x, y, x + w, y, x, y + 1.0f,
                           x + w, y, x + w, y + 1.0f, x, y + 1.0f};
    app.renderer().draw_triangles(top, 6, 0.35f, 0.42f, 0.50f, 0.9f);
    const float bot[12] = {x, y + h - 1.0f, x + w, y + h - 1.0f, x, y + h,
                           x + w, y + h - 1.0f, x + w, y + h, x, y + h};
    app.renderer().draw_triangles(bot, 6, 0.35f, 0.42f, 0.50f, 0.9f);
    float ty = y + kDbgPad;
    for (const DbgLine& ln : p.rows) {
        app.draw_text(x + kDbgPad + 1.0f, ty + 1.0f, ln.text, kDbgScale,
                      0.0f, 0.0f, 0.0f);
        app.draw_text(x + kDbgPad, ty, ln.text, kDbgScale, ln.r, ln.g, ln.b);
        ty += kDbgLineH;
    }
    return y + h;
}

std::string fmt(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof(buf), f, ap);
    va_end(ap);
    return std::string(buf);
}

}  // namespace

void draw_debug_overlay(App& app) {
    DebugOverlay& d = DebugOverlay::get();
    if (!d.any()) return;

    // The live fight (invalid on any non-fight screen).
    FightDebugSnapshot f;
    if (app.screens().top() != nullptr &&
        app.screens().current_id() == kScreenFight) {
        f = static_cast<FightScreen*>(app.screens().top())->debug_snapshot();
    }

    const float vw = static_cast<float>(app.view_w());
    const float vh = static_cast<float>(app.view_h());

    // ---- build the panels that are switched on ----------------------------
    DbgPanel ai, quest, coll, phys, dmg, fight, save, screens, perf;

    if (d.on[1]) {
        ai.title(app, "[1] AI (enemy)", 1.0f, 0.90f, 0.30f);
        if (f.valid) {
            ai.add(app, fmt("tactic_type=%d", f.tactic_type), 0.80f, 1.0f, 0.80f);
            ai.add(app, fmt("branch=%s stage=%s",
                            f.branch.empty() ? "-" : f.branch.c_str(),
                            f.stage.c_str()), 0.80f, 1.0f, 0.80f);
            ai.add(app, fmt("fk=%d aqa=%d wb=%d gate=%d", f.fk, f.aqa, f.wb,
                            f.gate ? 1 : 0), 0.80f, 1.0f, 0.80f);
            ai.add(app, fmt("chosen=%s",
                            f.chosen.empty() ? "(none)" : f.chosen.c_str()),
                   0.80f, 1.0f, 0.80f);
            ai.add(app, fmt("dist=%.1f enemy=(%.1f,%.1f)",
                            static_cast<double>(f.dist),
                            static_cast<double>(f.enemy_x),
                            static_cast<double>(f.enemy_y)),
                   0.80f, 1.0f, 0.80f);
        } else {
            ai.add(app, "(no fight)", 0.70f, 0.70f, 0.70f);
        }
    }

    if (d.on[2]) {
        quest.title(app, "[2] Quest", 0.70f, 1.0f, 1.0f);
        try {
            sf2::app::QuestEngine& q = app.quest_engine();
            const std::size_t modal = q.has_dialog() ? q.modal_index() : 0;
            std::string step;
            try { step = app.save().load().story_step(); } catch (const std::exception&) {}
            quest.add(app, fmt("step=%s", step.empty() ? "-" : step.c_str()),
                      0.80f, 1.0f, 1.0f);
            quest.add(app, fmt("dialogs=%zu modal_i=%zu%s", q.dialog_count(), modal,
                               q.has_dialog() ? " BLOCKING" : ""), 0.80f, 1.0f, 1.0f);
            if (q.has_dialog()) {
                quest.add(app, fmt("dlg=%s %s", q.dialog().type.c_str(),
                                   q.dialog().title.c_str()), 1.0f, 0.90f, 0.60f);
            }
        } catch (const std::exception&) {
            quest.add(app, "(quest engine unavailable)", 0.70f, 0.70f, 0.70f);
        }
    }

    if (d.on[3]) {
        coll.title(app, "[2] Collision", 1.0f, 0.70f, 0.40f);
        if (f.valid) {
            coll.add(app, fmt("P iv=[%s] block=%d", f.iv_player.c_str(), f.block_p),
                     1.0f, 0.85f, 0.70f);
            coll.add(app, fmt("E iv=[%s] block=%d", f.iv_enemy.c_str(), f.block_e),
                     1.0f, 0.85f, 0.70f);
            coll.add(app, fmt("caps P=%d E=%d%s%s", f.caps_p, f.caps_e,
                              f.cap_hit ? " HIT " : "",
                              f.cap_hit ? f.cap_hit_pair.c_str() : ""),
                     0.95f, 0.95f, 0.95f);
        } else {
            coll.add(app, "(no fight)", 0.70f, 0.70f, 0.70f);
        }
    }

    if (d.on[4]) {
        phys.title(app, "[2] Physics", 0.60f, 0.90f, 1.0f);
        if (f.valid) {
            phys.add(app, fmt("rag=%d ragf=%d", f.rag ? 1 : 0, f.ragf),
                     0.70f, 0.95f, 1.0f);
            phys.add(app, fmt("cloth +%.1f %s", static_cast<double>(f.cloth_worst),
                              f.cloth_edge.empty() ? "-" : f.cloth_edge.c_str()),
                     0.70f, 0.95f, 1.0f);
        } else {
            phys.add(app, "(no fight)", 0.70f, 0.70f, 0.70f);
        }
    }

    if (d.on[5]) {
        dmg.title(app, "[1] Damage", 1.0f, 0.50f, 0.50f);
        if (f.valid) {
            dmg.add(app, fmt("P hp=%.0f/%.0f dealt=%.0f",
                             static_cast<double>(f.hp_p),
                             static_cast<double>(f.mhp_p),
                             static_cast<double>(f.mhp_e - f.hp_e)),
                    1.0f, 0.75f, 0.75f);
            dmg.add(app, fmt("E hp=%.0f/%.0f dealt=%.0f",
                             static_cast<double>(f.hp_e),
                             static_cast<double>(f.mhp_e),
                             static_cast<double>(f.mhp_p - f.hp_p)),
                    1.0f, 0.75f, 0.75f);
            // The last landed hits (for the final statistics): newest last.
            const std::size_t shown = f.hit_lines.size() > 5 ? 5 : f.hit_lines.size();
            for (std::size_t i = f.hit_lines.size() - shown; i < f.hit_lines.size(); ++i) {
                dmg.add(app, f.hit_lines[i], 0.95f, 0.70f, 0.70f);
            }
        } else {
            dmg.add(app, "(no fight)", 0.70f, 0.70f, 0.70f);
        }
    }

    if (d.on[6]) {
        fight.title(app, "[1] Fight", 0.70f, 1.0f, 0.70f);
        if (f.valid) {
            fight.add(app, fmt("frame=%d phase=%d round=%d timer=%d", f.frame,
                               f.phase, f.round, f.timer), 0.80f, 1.0f, 0.80f);
            fight.add(app, fmt("taps=%d screen=%d depth=%zu", f.taps,
                               static_cast<int>(app.screens().current_id()),
                               app.screens().stack().size()),
                      0.80f, 1.0f, 0.80f);
        } else {
            fight.add(app, fmt("screen=%d depth=%zu",
                               static_cast<int>(app.screens().current_id()),
                               app.screens().stack().size()),
                      0.80f, 1.0f, 0.80f);
        }
    }

    if (d.on[7]) {
        save.title(app, "[3] Save", 1.0f, 0.90f, 0.50f);
        try {
            const sf2::app::WarriorSave w = app.save().load();
            save.add(app, fmt("money=%lld level=%d",
                              static_cast<long long>(w.money), w.level),
                     1.0f, 0.95f, 0.70f);
            save.add(app, fmt("weapon=%s", w.weapon.c_str()), 1.0f, 0.95f, 0.70f);
        } catch (const std::exception&) {
            save.add(app, "(no save)", 0.70f, 0.70f, 0.70f);
        }
    }

    if (d.on[8]) {
        screens.title(app, "[3] Screens", 0.85f, 0.85f, 1.0f);
        screens.add(app, fmt("id=%d depth=%zu",
                             static_cast<int>(app.screens().current_id()),
                             app.screens().stack().size()),
                    0.85f, 0.85f, 1.0f);
        std::string names;
        for (const auto& s : app.screens().stack()) {
            if (s == nullptr) continue;
            if (!names.empty()) names += " > ";
            names += fmt("%d", static_cast<int>(s->id()));
        }
        if (!names.empty()) {
            screens.add(app, names, 0.85f, 0.85f, 1.0f);
        }
    }

    if (d.on[9]) {
        const double dt = g_perf.dt_ms;
        const double fps = dt > 0.0 ? 1000.0 / dt : 0.0;
        const double avg_fps = g_perf.avg_ms > 0.0 ? 1000.0 / g_perf.avg_ms : 0.0;
        const double low_fps =
            g_perf.low01_ms > 0.0 ? 1000.0 / g_perf.low01_ms : 0.0;
        const double gpu = g_perf.gpu_ms;
        perf.title(app, "[4] Performance", 0.90f, 0.90f, 1.0f);
        perf.add(app, fmt("fps=%.1f  avg=%.1f  low0.1=%.1f", fps, avg_fps,
                          low_fps), 0.90f, 0.95f, 1.0f);
        perf.add(app, fmt("frame=%.2fms  update=%.2f  render=%.2f  steps=%d",
                          dt, g_perf.update_ms, g_perf.render_ms, g_perf.steps),
                 0.85f, 0.90f, 1.0f);
        perf.add(app, fmt("cpu=%.0f%%  proc=%.0f%%  gpu=%s", g_perf.cpu * 100.0,
                          g_perf.proc * 100.0,
                          gpu >= 0.0 ? fmt("%.2fms/%.0f%%", gpu,
                                           gpu / 16.667 * 100.0).c_str()
                                     : "n/a"),
                 0.85f, 0.90f, 1.0f);
        perf.add(app, fmt("frames=%llu  stage=%s", g_perf.frames,
                          g_perf.stage.c_str()), 0.80f, 0.85f, 0.95f);
        // three blank rows reserve the graph area (drawn after the layout)
        perf.add(app, "", 0.0f, 0.0f, 0.0f);
        perf.add(app, "", 0.0f, 0.0f, 0.0f);
        perf.add(app, "", 0.0f, 0.0f, 0.0f);
    }

    // ---- layout -----------------------------------------------------------
    // Every panel owns a RECTANGLE and a flow panel is pushed past anything
    // already placed that it would touch (the floating AI plate included), so
    // no two panels can share pixels regardless of screen size or camera.
    struct DbgRect {
        float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
    };
    std::vector<DbgRect> placed;
    auto hits = [](const DbgRect& a, const DbgRect& b) {
        return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h &&
               b.y < a.y + a.h;
    };
    auto settle_down = [&](DbgRect r) {
        for (bool moved = true; moved;) {
            moved = false;
            for (const DbgRect& o : placed) {
                if (hits(r, o)) {
                    r.y = o.y + o.h + kDbgGap;
                    moved = true;
                }
            }
        }
        return r;
    };
    auto settle_up = [&](DbgRect r) {
        for (bool moved = true; moved;) {
            moved = false;
            for (const DbgRect& o : placed) {
                if (hits(r, o)) {
                    r.y = o.y - r.h - kDbgGap;
                    moved = true;
                }
            }
        }
        if (r.y < kDbgEdge) r.y = kDbgEdge;
        return r;
    };
    DbgRect perf_rect;
    auto place = [&](const DbgPanel& p, const DbgRect& r) {
        dbg_panel(app, p, r.x, r.y);
        placed.push_back(r);
        if (&p == &perf) perf_rect = r;
    };

    // Panel 1 is anchored ABOVE THE OPPONENT (the user's "действие ИИ над
    // противником"): the enemy's feet project through the fight camera, the
    // plate hangs over the head and a thin connector ties it to the fighter.
    // Without a live fight (or with the fighter off-screen) it joins the left
    // flow instead.
    if (!ai.rows.empty() && f.valid && f.enemy_screen_valid) {
        if (std::getenv("SF2_DEBUG_OVERLAY_POS") != nullptr) {
            std::fprintf(stdout, "[dbgpos] esx=%.1f esy=%.1f valid=%d\n",
                         static_cast<double>(f.enemy_screen_x),
                         static_cast<double>(f.enemy_screen_y),
                         f.enemy_screen_valid ? 1 : 0);
            std::fflush(stdout);
        }
        const float w = ai.box_w();
        const float h = ai.height();
        float x = f.enemy_screen_x - w * 0.5f;
        x = std::max(kDbgEdge, std::min(x, vw - kDbgEdge - w));
        float y = f.enemy_screen_y - h - 190.0f;
        y = std::max(kDbgEdge, std::min(y, vh - h - 12.0f));
        const DbgRect r = settle_down(DbgRect{x, y, w, h});
        place(ai, r);
        const float cx = r.x + w * 0.5f;
        const float bottom = r.y + h;
        const float head_y = f.enemy_screen_y - 150.0f;
        if (head_y > bottom) {
            const float lead[12] = {cx - 1.0f, bottom, cx + 1.0f, bottom,
                                    cx - 1.0f, head_y, cx + 1.0f, bottom,
                                    cx + 1.0f, head_y, cx - 1.0f, head_y};
            app.renderer().draw_triangles(lead, 6, 1.0f, 0.9f, 0.3f, 0.55f);
        }
    }

    auto flow = [&](std::initializer_list<const DbgPanel*> panels, bool right) {
        float y = kDbgEdge;
        for (const DbgPanel* p : panels) {
            if (p == nullptr || p->rows.empty()) continue;
            const float x = right ? vw - kDbgEdge - p->box_w() : kDbgEdge;
            const DbgRect r = settle_down(DbgRect{x, y, p->box_w(), p->height()});
            place(*p, r);
            y = r.y + r.h + kDbgGap;
        }
    };
    // Panel 1 joins the left flow only when it is not floating over the enemy.
    if (!(!ai.rows.empty() && f.valid && f.enemy_screen_valid)) {
        flow({&ai}, false);
    }
    flow({&coll, &phys}, false);
    flow({&dmg, &fight, &save, &perf}, true);

    // The frame-time graph inside the reserved rows of the [4] panel: one bar
    // per frame (green < 16.7 ms, amber < 33 ms, red above), plus the 60 fps
    // budget line. The window is the last 120 frames.
    if (d.on[9] && perf_rect.w > 0.0f) {
        const float gx = perf_rect.x + kDbgPad;
        const float gw = perf_rect.w - kDbgPad * 2.0f;
        const float gh = 3.0f * kDbgLineH;
        const float gy1 = perf_rect.y + perf_rect.h - kDbgPad;
        const float gy0 = gy1 - gh;
        const float bg[12] = {gx, gy0, gx + gw, gy0, gx, gy1,
                              gx + gw, gy0, gx + gw, gy1, gx, gy1};
        app.renderer().draw_triangles(bg, 6, 0.05f, 0.06f, 0.08f, 0.85f);
        const int n = g_perf.ring.count;
        const int shown = n < 120 ? n : 120;
        if (shown > 0) {
            const float bw = gw / 120.0f;
            for (int i = 0; i < shown; ++i) {
                const float ms = g_perf.ring.at(n - shown + i);
                float hh = ms / 33.34f;
                if (hh > 1.0f) hh = 1.0f;
                const float x = gx + static_cast<float>(i) * bw;
                const float y = gy1 - hh * gh;
                const float r = hh < 0.5f ? 0.35f : (hh < 0.9f ? 0.95f : 1.0f);
                const float g = hh < 0.5f ? 0.95f : (hh < 0.9f ? 0.80f : 0.30f);
                const float b = hh < 0.5f ? 0.45f : 0.20f;
                const float v[12] = {x, y, x + bw * 0.85f, y, x, gy1,
                                     x + bw * 0.85f, y, x + bw * 0.85f, gy1,
                                     x, gy1};
                app.renderer().draw_triangles(v, 6, r, g, b, 0.95f);
            }
        }
        // the 16.7 ms budget line
        const float by = gy1 - (16.7f / 33.34f) * gh;
        const float bl[12] = {gx, by, gx + gw, by, gx, by + 1.0f,
                              gx + gw, by, gx + gw, by + 1.0f, gx, by + 1.0f};
        app.renderer().draw_triangles(bl, 6, 0.55f, 0.75f, 1.0f, 0.55f);
    }

    auto bottom = [&](const DbgPanel& p, bool right) {
        if (p.rows.empty()) return;
        const float x = right ? vw - kDbgEdge - p.box_w() : kDbgEdge;
        const float y0 = std::max(kDbgEdge, vh - p.height() - 12.0f);
        DbgRect r = settle_down(DbgRect{x, y0, p.box_w(), p.height()});
        if (r.y + r.h > vh - 4.0f) {
            r = settle_up(DbgRect{x, y0, p.box_w(), p.height()});
        }
        if (r.y + r.h > vh - 4.0f) r.y = vh - p.height() - 4.0f;
        place(p, r);
    };
    bottom(quest, false);
    bottom(screens, true);

    // [panel 3] Collision geometry, drawn AFTER the plates (the batch keeps
    // submission order, so the lines would otherwise be covered): one capsule
    // per segment, colour = fighter (player amber / enemy cyan), red = the
    // currently-open <Attack> capsules, white = target collidables, and a green
    // diamond where an attacker/target pair overlaps this frame.
    if (d.on[3] && f.valid && !f.cap_segs.empty()) {
        auto seg_quad = [&](float x1, float y1, float x2, float y2, float half,
                            float r, float g, float b, float a) {
            float dx = x2 - x1, dy = y2 - y1;
            const float len = std::sqrt(dx * dx + dy * dy);
            if (len < 0.0001f) {
                dx = 1.0f;
                dy = 0.0f;
            } else {
                dx /= len;
                dy /= len;
            }
            const float nx = -dy * half, ny = dx * half;
            const float v[12] = {x1 + nx, y1 + ny, x2 + nx, y2 + ny, x1 - nx, y1 - ny,
                                 x2 + nx, y2 + ny, x2 - nx, y2 - ny, x1 - nx, y1 - ny};
            app.renderer().draw_triangles(v, 6, r, g, b, a);
        };
        const float cull_lo = -600.0f;
        const float cull_hi_x = vw + 600.0f;
        const float cull_hi_y = vh + 600.0f;
        for (const FightDebugSnapshot::DbgSeg& sg : f.cap_segs) {
            // Skip segments entirely outside the view (a few capsules have
            // unresolved endpoints and would draw a line to the screen edge).
            if ((sg.x1 < cull_lo && sg.x2 < cull_lo) ||
                (sg.x1 > cull_hi_x && sg.x2 > cull_hi_x) ||
                (sg.y1 < cull_lo && sg.y2 < cull_lo) ||
                (sg.y1 > cull_hi_y && sg.y2 > cull_hi_y)) {
                continue;
            }
            if (sg.active_attack) {
                seg_quad(sg.x1, sg.y1, sg.x2, sg.y2, 1.6f, 1.0f, 0.15f, 0.15f, 0.95f);
            } else if (sg.side == 0) {
                seg_quad(sg.x1, sg.y1, sg.x2, sg.y2, 1.0f, 1.0f, 0.72f, 0.30f, 0.55f);
            } else {
                seg_quad(sg.x1, sg.y1, sg.x2, sg.y2, 1.0f, 0.35f, 0.85f, 1.0f, 0.55f);
            }
        }
        if (f.cap_hit) {
            const float cx = f.cap_hit_x, cy = f.cap_hit_y;
            const float m[12] = {cx, cy - 7.0f, cx + 7.0f, cy, cx, cy + 7.0f,
                                 cx, cy - 7.0f, cx, cy + 7.0f, cx - 7.0f, cy};
            app.renderer().draw_triangles(m, 6, 0.2f, 1.0f, 0.35f, 0.95f);
        }
    }
}

bool game_pack_available(const std::string& name) {
    static const std::set<std::string> kAvailable = move_pack_availability();
    return kAvailable.find(name) != kAvailable.end();
}

}  // namespace sf2::app
