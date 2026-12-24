#define TESLA_INIT_IMPL // If you have more than one file using the tesla header, only define this in the main one
#include <exception_wrap.hpp>
#include <tesla.hpp>    // The Tesla Header
#include <string>
#include <string_view>
#include <initializer_list>
#include "minIni/minIni.h"

namespace {

constexpr auto CONFIG_PATH = "/config/sys-patch/config.ini";
constexpr auto LOG_PATH = "/config/sys-patch/log.ini";

#define F(x) ((x) >> 4) // 8bit -> 4bit
constexpr tsl::Color colour_syspatch{F(0), F(255), F(200), F(255)};
constexpr tsl::Color colour_file{F(255), F(177), F(66), F(255)};
constexpr tsl::Color colour_unpatched{F(250), F(90), F(58), F(255)};
#undef F

bool g_reboot_needed{}; // set once any option has been changed

auto split_log_value(std::string_view value) -> std::pair<std::string, std::string> {
    if (value.empty()) {
        return {{}, {}};
    }

    const auto offset_start = value.rfind(" (0x");
    if (offset_start == std::string_view::npos || value.back() != ')') {
        return {std::string{value}, {}};
    }

    return {
        std::string{value.substr(0, offset_start)},
        std::string{value.substr(offset_start + 1, value.size() - offset_start - 2)}
    };
}

auto create_coloured_item(const std::string& text, const std::string& value, tsl::Color value_colour) {
    auto item = new tsl::elm::ListItem(text, value);
    item->setValueColor(value_colour);
    return item;
}

auto does_file_exist(const char* path) -> bool {
    Result rc{};
    FsFileSystem fs{};
    FsFile file{};
    char path_buf[FS_MAX_PATH]{};

    if (R_FAILED(fsOpenSdCardFileSystem(&fs))) {
        return false;
    }

    strcpy(path_buf, path);
    rc = fsFsOpenFile(&fs, path_buf, FsOpenMode_Read, &file);
    fsFileClose(&file);
    fsFsClose(&fs);
    return R_SUCCEEDED(rc);
}

// creates a directory, non-recursive!
auto create_dir(const char* path) -> bool {
    Result rc{};
    FsFileSystem fs{};
    char path_buf[FS_MAX_PATH]{};

    if (R_FAILED(fsOpenSdCardFileSystem(&fs))) {
        return false;
    }

    strcpy(path_buf, path);
    rc = fsFsCreateDirectory(&fs, path_buf);
    fsFsClose(&fs);
    return R_SUCCEEDED(rc);
}

struct ConfigEntry {
    ConfigEntry(const char* _section, const char* _key, bool default_value, u32 _min_fw_ver = 0, u32 _max_fw_ver = 0) :
        section{_section}, key{_key}, value{default_value}, min_fw_ver{_min_fw_ver}, max_fw_ver{_max_fw_ver} {
            this->load_value_from_ini();
        }

    void load_value_from_ini() {
        this->value = ini_getbool(this->section, this->key, this->value, CONFIG_PATH);
    }

    auto create_list_item(const char* text) {
        auto item = new tsl::elm::ToggleListItem(text, value);
        item->setStateChangedListener([this](bool new_value){
            this->value = new_value;
            ini_putl(this->section, this->key, this->value, CONFIG_PATH);
            g_reboot_needed = true;
        });
        return item;
    }

    auto is_for_fw(u32 fw_ver) const -> bool {
        return (!this->min_fw_ver || this->min_fw_ver <= fw_ver) && (!this->max_fw_ver || this->max_fw_ver >= fw_ver);
    }

    const char* const section;
    const char* const key;
    bool value;
    const u32 min_fw_ver; // 0 to ignore
    const u32 max_fw_ver; // 0 to ignore
};

// returns 0 on failure
auto get_fw_version() -> u32 {
    SetSysFirmwareVersion fw{};
    if (R_FAILED(setsysGetFirmwareVersion(&fw))) {
        return 0;
    }
    return MAKEHOSVERSION(fw.major, fw.minor, fw.micro);
}

struct PatchStatus {
    u32 patched;
    u32 total;
};

// skipped and disabled patches are not counted
auto get_patch_status() -> PatchStatus {
    PatchStatus status{};
    ini_browse([](const mTCHAR *Section, const mTCHAR *Key, const mTCHAR *Value, void *UserData){
        auto status = (PatchStatus*)UserData;
        const std::string_view value{Value};

        if (std::string_view{Section} == "stats" || value.starts_with("Skipped") || value.starts_with("Disabled")) {
            return 1;
        }

        status->total++;
        if (value.starts_with("Patched")) {
            status->patched++;
        }
        return 1;
    }, &status, LOG_PATH);
    return status;
}

class GuiBase : public tsl::Gui {
public:
    void update() override {
        if (g_reboot_needed && !m_reboot_shown) {
            m_reboot_shown = true;
            m_frame->setSubtitle("Reboot to apply");
        }
    }

protected:
    auto create_frame() -> tsl::elm::OverlayFrame* {
        m_frame = new tsl::elm::OverlayFrame("sys-patch", VERSION_WITH_HASH);
        m_frame->m_showWidget = true;
        return m_frame;
    }

private:
    tsl::elm::OverlayFrame* m_frame{};
    bool m_reboot_shown{};
};

class GuiOptions final : public GuiBase {
public:
    GuiOptions() { }

    tsl::elm::Element* createUI() override {
        auto frame = create_frame();
        auto list = new tsl::elm::List();

        list->addItem(new tsl::elm::CategoryHeader("Options"));
        list->addItem(config_patch_sysmmc.create_list_item("Patch sysMMC"));
        list->addItem(config_patch_emummc.create_list_item("Patch emuMMC"));
        list->addItem(config_logging.create_list_item("Logging"));
        list->addItem(config_version_skip.create_list_item("Version skip"));

        frame->setContent(list);
        return frame;
    }

    ConfigEntry config_patch_sysmmc{"options", "patch_sysmmc", true};
    ConfigEntry config_patch_emummc{"options", "patch_emummc", true};
    ConfigEntry config_logging{"options", "enable_logging", true};
    ConfigEntry config_version_skip{"options", "version_skip", true};
};

class GuiToggle final : public GuiBase {
public:
    GuiToggle() { }

    tsl::elm::Element* createUI() override {
        auto frame = create_frame();
        auto list = new tsl::elm::List();

        add_patches(list, "FS - 0100000000000000", {&config_noacidsigchk1, &config_noncasigchk1, &config_noncasigchk2, &config_noncasigchk3, &config_nocntchk1, &config_nocntchk2});
        add_patches(list, "LDR - 0100000000000001", {&config_noacidsigchk2});
        add_patches(list, "ERPT - 010000000000002B", {&config_no_erpt});
        add_patches(list, "ES - 0100000000000033", {&config_es1, &config_es2, &config_es3, &config_es4, &config_es5});
        add_patches(list, "AM - 0100000000000023", {&config_am1});
        add_patches(list, "OLSC - 010000000000003E", {&config_olsc1, &config_olsc2, &config_olsc3});
        add_patches(list, "NIFM - 010000000000000F", {&config_ctest1, &config_ctest2, &config_ctest3});
        add_patches(list, "NIM - 0100000000000025", {&config_nim1, &config_nim_fw1, &config_nim_fw2, &config_nim_fw3, &config_nim_fw4, &config_nim_fw5});
        add_patches(list, "NS - 010000000000001F", {&config_ns1});

        frame->setContent(list);
        return frame;
    }

    void add_patches(tsl::elm::List* list, const char* header, std::initializer_list<ConfigEntry*> entries) {
        bool has_header{};
        for (auto entry : entries) {
            // sys-patch tries every patch if version skip is off, so show them all
            if (m_version_skip && m_fw_version && !entry->is_for_fw(m_fw_version)) {
                continue;
            }
            if (!has_header) {
                has_header = true;
                list->addItem(new tsl::elm::CategoryHeader(header));
            }
            list->addItem(entry->create_list_item(entry->key));
        }
    }

    const u32 m_fw_version{get_fw_version()};
    const bool m_version_skip{ini_getbool("options", "version_skip", 1, CONFIG_PATH) != 0};

    ConfigEntry config_noacidsigchk1{"fs", "noacidsigchk_1.0.0-9.2.0", true, 0, MAKEHOSVERSION(9, 2, 0)};
    ConfigEntry config_noncasigchk1{"fs", "noncasigchk_1.0.0-3.0.2", true, MAKEHOSVERSION(1, 0, 0), MAKEHOSVERSION(3, 0, 2)};
    ConfigEntry config_noncasigchk2{"fs", "noncasigchk_4.0.0-16.1.0", true, MAKEHOSVERSION(4, 0, 0), MAKEHOSVERSION(16, 1, 0)};
    ConfigEntry config_noncasigchk3{"fs", "noncasigchk_17.0.0+", true, MAKEHOSVERSION(17, 0, 0)};
    ConfigEntry config_nocntchk1{"fs", "nocntchk_1.0.0-18.1.0", true, MAKEHOSVERSION(1, 0, 0), MAKEHOSVERSION(18, 1, 0)};
    ConfigEntry config_nocntchk2{"fs", "nocntchk_19.0.0+", true, MAKEHOSVERSION(19, 0, 0)};
    ConfigEntry config_noacidsigchk2{"ldr", "noacidsigchk_10.0.0+", true, MAKEHOSVERSION(10, 0, 0)};
    ConfigEntry config_no_erpt{"erpt", "no_erpt", true, MAKEHOSVERSION(10, 0, 0)};
    ConfigEntry config_es1{"es", "es_1.0.0-8.1.1", true, MAKEHOSVERSION(1, 0, 0), MAKEHOSVERSION(8, 1, 1)};
    ConfigEntry config_es2{"es", "es_9.0.0-11.0.1", true, MAKEHOSVERSION(9, 0, 0), MAKEHOSVERSION(11, 0, 1)};
    ConfigEntry config_es3{"es", "es_12.0.0-18.1.0", true, MAKEHOSVERSION(12, 0, 0), MAKEHOSVERSION(18, 1, 0)};
    ConfigEntry config_es4{"es", "es_19.0.0-21.2.0", true, MAKEHOSVERSION(19, 0, 0), MAKEHOSVERSION(21, 2, 0)};
    ConfigEntry config_es5{"es", "es_22.0.0+", true, MAKEHOSVERSION(22, 0, 0)};
    ConfigEntry config_am1{"am", "am_homebrew_fix_22.0.0+", true, MAKEHOSVERSION(22, 0, 0), MAKEHOSVERSION(22, 0, 0)};
    ConfigEntry config_olsc1{"olsc", "olsc_6.0.0-14.1.2", true, MAKEHOSVERSION(6, 0, 0), MAKEHOSVERSION(14, 1, 2)};
    ConfigEntry config_olsc2{"olsc", "olsc_15.0.0-18.1.0", true, MAKEHOSVERSION(15, 0, 0), MAKEHOSVERSION(18, 1, 0)};
    ConfigEntry config_olsc3{"olsc", "olsc_19.0.0+", true, MAKEHOSVERSION(19, 0, 0)};
    ConfigEntry config_ctest1{"nifm", "ctest_1.0.0-19.0.1", true, 0, MAKEHOSVERSION(19, 0, 1)};
    ConfigEntry config_ctest2{"nifm", "ctest_20.0.0+", true, MAKEHOSVERSION(20, 0, 0), MAKEHOSVERSION(23, 5, 255)};
    ConfigEntry config_ctest3{"nifm", "ctest_23.6.0+", true, MAKEHOSVERSION(23, 6, 0)};
    ConfigEntry config_nim1{"nim", "blankcal0crashfix_17.0.0+", true, MAKEHOSVERSION(17, 0, 0)};
    ConfigEntry config_nim_fw1{"nim", "blockfirmwareupdates_1.0.0-5.1.0", true, MAKEHOSVERSION(1, 0, 0), MAKEHOSVERSION(5, 1, 0)};
    ConfigEntry config_nim_fw2{"nim", "blockfirmwareupdates_6.0.0-6.2.0", true, MAKEHOSVERSION(6, 0, 0), MAKEHOSVERSION(6, 2, 0)};
    ConfigEntry config_nim_fw3{"nim", "blockfirmwareupdates_7.0.0-10.2.0", true, MAKEHOSVERSION(7, 0, 0), MAKEHOSVERSION(10, 2, 0)};
    ConfigEntry config_nim_fw4{"nim", "blockfirmwareupdates_11.0.0-11.0.1", true, MAKEHOSVERSION(11, 0, 0), MAKEHOSVERSION(11, 0, 1)};
    ConfigEntry config_nim_fw5{"nim", "blockfirmwareupdates_12.0.0+", true, MAKEHOSVERSION(12, 0, 0)};
    ConfigEntry config_ns1{"ns", "force_gamecard_region_to_global", true, MAKEHOSVERSION(9, 0, 0)};
};

class GuiLog final : public GuiBase {
public:
    GuiLog() { }

    tsl::elm::Element* createUI() override {
        auto frame = create_frame();
        auto list = new tsl::elm::List();

        if (does_file_exist(LOG_PATH)) {
            struct CallbackUser {
                tsl::elm::List* list;
                std::string last_section;
            } callback_userdata{list};

            ini_browse([](const mTCHAR *Section, const mTCHAR *Key, const mTCHAR *Value, void *UserData){
                auto user = (CallbackUser*)UserData;
                std::string_view value{Value};
                const auto [status, detail] = split_log_value(value);

                if (status == "Skipped") {
                    return 1;
                }

                if (user->last_section != Section) {
                    user->last_section = Section;
                    user->list->addItem(new tsl::elm::CategoryHeader("Log: " + user->last_section));
                }

                if (status.starts_with("Patched")) {
                    const auto is_sys_patch = status.ends_with("(sys-patch)");
                    const auto display_value = detail.empty() ? std::string{"Patched"} : "Patched @ " + detail;
                    user->list->addItem(create_coloured_item(
                        Key,
                        display_value,
                        is_sys_patch ? colour_syspatch : colour_file
                    ));
                } else if (status.starts_with("Unpatched") || status.starts_with("Disabled")) {
                    user->list->addItem(create_coloured_item(Key, Value, colour_unpatched));
                } else if (user->last_section == "stats") {
                    user->list->addItem(create_coloured_item(Key, Value, tsl::infoTextColor));
                } else {
                    user->list->addItem(new tsl::elm::ListItem(Key, Value));
                }

                return 1;
            }, &callback_userdata, LOG_PATH);
        } else {
            list->addItem(new tsl::elm::ListItem("No log found!"));
        }

        frame->setContent(list);
        return frame;
    }
};

class GuiMain final : public GuiBase {
public:
    GuiMain() { }

    tsl::elm::Element* createUI() override {
        auto frame = create_frame();
        auto list = new tsl::elm::List();

        auto options = new tsl::elm::ListItem("Options", ult::DROPDOWN_SYMBOL);
        auto toggle = new tsl::elm::ListItem("Toggle patches", ult::DROPDOWN_SYMBOL);
        auto log = new tsl::elm::ListItem("Log", ult::DROPDOWN_SYMBOL);

        options->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                tsl::changeTo<GuiOptions>();
                return true;
            }
            return false;
        });

        toggle->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                tsl::changeTo<GuiToggle>();
                return true;
            }
            return false;
        });

        log->setClickListener([](u64 keys) -> bool {
            if (keys & HidNpadButton_A) {
                tsl::changeTo<GuiLog>();
                return true;
            }
            return false;
        });

        const auto status = get_patch_status();
        auto status_header = new tsl::elm::CategoryHeader("Menu");
        if (status.total) {
            const auto all_patched = status.patched == status.total;
            status_header->setValue(std::to_string(status.patched) + "/" + std::to_string(status.total) + " patched", all_patched ? colour_syspatch : colour_unpatched);
        } else {
            status_header->setValue(does_file_exist(LOG_PATH) ? "Not patched" : "No log", colour_unpatched);
        }
        list->addItem(status_header);
        list->addItem(options);
        list->addItem(toggle);
        list->addItem(log);

        frame->setContent(list);
        return frame;
    }
};

// libultrahand already initialized fs, hid, pl, pmdmnt, hid:sys and set:sys
class SysPatchOverlay final : public tsl::Overlay {
public:
    std::unique_ptr<tsl::Gui> loadInitialGui() override {
        return initially<GuiMain>();
    }
};

} // namespace

int main(int argc, char **argv) {
    create_dir("/config/");
    create_dir("/config/sys-patch/");
    return tsl::loop<SysPatchOverlay>(argc, argv);
}
