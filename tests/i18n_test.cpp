#include "../src/i18n.hpp"
#include "../src/overlay_lang.hpp"
#include "../src/menu_native.hpp"
#include "../src/menu_settings.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#define CHECK(x)                                                                                                       \
    do {                                                                                                               \
        if (!(x)) {                                                                                                    \
            std::cerr << "FAIL line " << __LINE__ << ": " << #x << "\n";                                               \
            return 1;                                                                                                  \
        }                                                                                                              \
    } while (0)

int main(int argc, char** argv)
{
    namespace fs = std::filesystem;
    using namespace fm;

    // Basic validation and path traversal protection.
    CHECK(i18n::valid_code("en"));
    CHECK(i18n::valid_code("zh-CN"));
    CHECK(i18n::valid_code("pt_BR"));
    CHECK(!i18n::valid_code("a"));
    CHECK(!i18n::valid_code("../zh-CN"));
    CHECK(!i18n::valid_code("zh\\CN"));
    CHECK(!i18n::valid_code("zh/CN"));
    CHECK(!i18n::valid_code("a b"));

    // ASCII-only case folding preserves UTF-8 multibyte text.
    CHECK(i18n::ascii_upper("Playback") == "PLAYBACK");
    CHECK(i18n::ascii_upper("播放") == "播放");
    CHECK(i18n::ascii_upper("a播放z") == "A播放Z");
    CHECK(i18n::has_cjk_chars("自定义电台"));
    CHECK(!i18n::has_cjk_chars("Custom Radio"));
    CHECK(!i18n::has_cjk_chars("Привет"));

    // Placeholder formatting handles reordering and prevents recursive replacement.
    CHECK(i18n::format("{1} - {0}", {"A", "B"}) == "B - A");
    CHECK(i18n::format("{0} / {1}", {"{1}", "X"}) == "{1} / X");

    // Prepare a temp lang directory.
    const fs::path tmp = fs::temp_directory_path() / "gta6cr-i18n-test";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    const std::string zh_pack =
        "\xef\xbb\xbf"
        "@code=zh-CN\n"
        "@name=简体中文\n"
        "; comment line\n"
        "tab.playback=播放\n"
        "section.volume=音量\n"
        "station.default_name=自定义电台\n"
        "field.volume.label=音量\n"
        "fmt.pair={0}（{1}）\n"
        "multiline=第一行\\n第二行\n";
    {
        std::ofstream f(tmp / "zh-CN.ini", std::ios::binary);
        f.write(zh_pack.data(), (std::streamsize)zh_pack.size());
    }

    // auto resolution rules.
    CHECK(i18n::resolve_locale("auto", tmp.wstring(), L"en-US") == "en");
    CHECK(i18n::resolve_locale("auto", tmp.wstring(), L"zh-CN") == "zh-CN");
    CHECK(i18n::resolve_locale("auto", tmp.wstring(), L"zh-Hans-CN") == "zh-CN");
    // Traditional Chinese falls back to zh-CN when zh-TW.ini is absent.
    CHECK(i18n::resolve_locale("auto", tmp.wstring(), L"zh-TW") == "zh-CN");
    CHECK(i18n::resolve_locale("auto", tmp.wstring(), L"zh-Hant-HK") == "zh-CN");
    CHECK(i18n::resolve_locale("auto", tmp.wstring(), L"fr-FR") == "en");
    CHECK(i18n::resolve_locale("..\\zh-CN", tmp.wstring(), L"en-US") == "en");

    // Load zh-CN and verify lookup, unescaping, formatting, and English fallback.
    CHECK(i18n::init("zh-CN", tmp.wstring()));
    CHECK(i18n::locale() == "zh-CN");
    CHECK(i18n::is_cjk());
    CHECK(i18n::tab_title(0) == "播放");
    CHECK(i18n::tab_title_upper(0) == "播放");
    CHECK(i18n::section_name("Volume") == "音量");
    CHECK(i18n::default_station_name() == "自定义电台");
    CHECK(i18n::tr("multiline", "fallback") == "第一行\n第二行");
    CHECK(i18n::trf("fmt.pair", "{0} ({1})", {"摇滚", "3"}) == "摇滚（3）");
    CHECK(i18n::tr("missing.key", "English Fallback") == "English Fallback");

    // NativePane operates cleanly with localized tab/section labels and rejects nothing stale.
    {
        menu::Actions act;
        act.load = [](auto& m) { m["language"] = "zh-CN"; return true; };
        act.save = [](const auto&, const auto&, const auto&) { return std::string{}; };
        menu::NativePane pane;
        pane.open(act);
        CHECK(!pane.items().empty());
        CHECK(pane.items()[0].tab == "播放");
        CHECK(pane.items()[0].section == "音量");
        pane.tab(0);
        CHECK(pane.apply(0, 50, pane.items()[0].token));
    }

    // Adding a custom pack file extends available_locales without recompiling.
    {
        std::ofstream f(tmp / "zh-TW.ini", std::ios::binary);
        f << "@code=zh-TW\n@name=繁體中文\ntab.playback=播放\nstation.default_name=自訂電台\n";
    }
    CHECK(i18n::resolve_locale("auto", tmp.wstring(), L"zh-Hant-TW") == "zh-TW");
    const auto list = i18n::available_locales(tmp.wstring());
    CHECK(list.size() == 4); // auto, en, zh-CN, zh-TW

    // Validate the real packaged zh-CN.ini if path provided as argv[1].
    if (argc > 1) {
        const fs::path lang_dir = argv[1];
        CHECK(i18n::init("zh-CN", lang_dir.wstring()));
        CHECK(i18n::locale() == "zh-CN");
        CHECK(i18n::default_station_name() == "自定义电台");
        CHECK(i18n::tr("sidebar.radio_settings", "") == "自定义电台设置");
        CHECK(i18n::tr("hud.now_playing", "") == "正在播放");
        CHECK(i18n::field_label("language", "") == "界面语言");
        CHECK(menu::valid(*menu::field("language"), "auto"));
        CHECK(menu::valid(*menu::field("language"), "en"));
        CHECK(menu::valid(*menu::field("language"), "zh-CN"));
        CHECK(!menu::valid(*menu::field("language"), "../bad"));
        // Russian pack and the fork's overlay translations: already Russian text stays unchanged.
        const bool previous_overlay_ru = fm::g_overlay_ru;
        fm::overlay_language("ru");
        CHECK(i18n::init("ru", lang_dir.wstring()));
        CHECK(i18n::locale() == "ru");
        CHECK(!i18n::is_cjk());
        CHECK(i18n::field_label("language", "") == "Язык интерфейса");
        CHECK(i18n::field_label("key_like", "") == "Клавиатура: лайк трека");
        CHECK(i18n::tr("sidebar.radio_settings", "") == "Настройки своего радио");
        const std::string ru_action = i18n::tr("action.next_song", "Next song");
        CHECK(fm::tr_control(ru_action) == "СЛЕДУЮЩИЙ ТРЕК");
        CHECK(fm::tr_control(i18n::trf("hud.hold_label", "{0} (hold {1}s)", {ru_action, "1.5"})) == "СЛЕДУЮЩИЙ ТРЕК (удерж. 1,5 с)");
        CHECK(fm::tr_control("Next song") == "СЛЕДУЮЩИЙ ТРЕК");
        CHECK(fm::tr_control("Play / pause (hold 2s)") == "ИГРА / ПАУЗА (удерж. 2 с)");
        const std::string ru_volume = i18n::trf("note.volume_level", "{0} volume {1}%", {"Яндекс Музыка", "80"});
        CHECK(ru_volume == "Громкость (Яндекс Музыка): 80%");
        CHECK(fm::tr_note(ru_volume) == ru_volume);
        CHECK(fm::tr_note("Яндекс Музыка volume 80%") == ru_volume);
        CHECK(fm::tr_note("Custom Radio volume 80%") == "Громкость радио 80%");
        const std::string ru_shuffle = i18n::tr("note.shuffle_on", "Shuffle on");
        CHECK(ru_shuffle == "Случайный порядок включён");
        CHECK(fm::tr_note(ru_shuffle) == ru_shuffle);
        CHECK(fm::tr_note("Shuffle on") == ru_shuffle);
        CHECK(i18n::init("en", lang_dir.wstring()));
        fm::overlay_language("en");
        CHECK(i18n::trf("note.volume_level", "{0} volume {1}%", {"Custom", "80"}) == "Custom volume 80%");
        CHECK(fm::tr_note("Custom volume 80%") == "Custom volume 80%");
        CHECK(fm::tr_control("Next song") == "Next song");
        fm::g_overlay_ru = previous_overlay_ru;
    }

    // Missing pack gracefully falls back to English.
    CHECK(!i18n::init("nonexistent", tmp.wstring()));
    CHECK(i18n::locale() == "en");
    CHECK(!i18n::is_cjk());
    CHECK(i18n::default_station_name() == "Custom");

    i18n::reset_to_english();
    fs::remove_all(tmp, ec);
    std::cout << "i18n tests passed\n";
    return 0;
}
