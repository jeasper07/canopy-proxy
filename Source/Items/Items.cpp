#include "../Main/DataDir.hpp"
#include "Items.hpp"
#include "../Logger/Logger.hpp"
#include "../Functions/Functions.hpp"

#include <windows.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

std::vector<Items> items;
bool ALREADY_INJECTED = false;

namespace {

constexpr char kXorKey[] = "PBG892FXX982ABC*";
constexpr size_t kXorKeyLength = sizeof(kXorKey) - 1;

/* @important: version 25, 26 and 27 each appended fields to the record. The
   upstream parser only knew the v24 layout and then tried to *re-sync* itself by
   assuming every record starts with its own index as a u32. That assumption is
   wrong for v25+ (the record starts with id u32, flags u16, action_type u8,
   material u8), which is why a live file failed at item 17 of 16580.

   Field order below is taken from a reader that works against a real v27 file,
   and every read is bounds-checked: a truncated or future file is reported
   instead of read past the end. */
class Reader {
public:
    explicit Reader(const std::vector<uint8_t>& data) : data_(data) {}

    uint8_t U8() {
        Need(1);
        return data_[pos_++];
    }

    uint16_t U16() {
        Need(2);
        const uint16_t value = static_cast<uint16_t>(data_[pos_] | (data_[pos_ + 1] << 8));
        pos_ += 2;
        return value;
    }

    uint32_t U32() {
        Need(4);
        const uint32_t value = static_cast<uint32_t>(data_[pos_])
            | (static_cast<uint32_t>(data_[pos_ + 1]) << 8)
            | (static_cast<uint32_t>(data_[pos_ + 2]) << 16)
            | (static_cast<uint32_t>(data_[pos_ + 3]) << 24);
        pos_ += 4;
        return value;
    }

    void Skip(size_t count) {
        Need(count);
        pos_ += count;
    }

    std::string PlainString() {
        const size_t length = U16();
        Need(length);
        std::string out(reinterpret_cast<const char*>(&data_[pos_]), length);
        pos_ += length;
        return out;
    }

    std::string XorString(size_t keyStart) {
        const size_t length = U16();
        Need(length);
        std::string out(length, '\0');
        for (size_t i = 0; i < length; ++i) {
            out[i] = static_cast<char>(data_[pos_ + i]
                ^ static_cast<uint8_t>(kXorKey[(keyStart + i) % kXorKeyLength]));
        }
        pos_ += length;
        return out;
    }

    size_t Size() const { return data_.size(); }
    size_t Position() const { return pos_; }

private:
    void Need(size_t count) const {
        if (pos_ + count > data_.size()) {
            throw std::runtime_error("truncated at offset " + std::to_string(pos_)
                + " (needed " + std::to_string(count) + " more bytes)");
        }
    }

    const std::vector<uint8_t>& data_;
    size_t pos_ = 0;
};

/* Every items.dat the proxy could use; the newest one wins.
     1. GROWTOPIA_ITEMS_DAT (testing override, always used when set)
     2. <game folder>\cache\items.dat for every folder System::growtopiaDirs()
        finds - including the ANSI-spelled C:\Users\agaç\... the installer uses
     3. items.dat in the data folder (DataDir.hpp, manual fallback) */
std::filesystem::path getGrowtopiaItemsPath() {
    if (const wchar_t* overridePath = _wgetenv(L"GROWTOPIA_ITEMS_DAT")) {
        if (*overridePath) return std::filesystem::path(overridePath);
    }

    std::vector<std::filesystem::path> candidates;
    for (const auto& dir : System::growtopiaDirs()) candidates.push_back(dir / L"cache" / L"items.dat");

    candidates.push_back(DataFile(L"items.dat"));

    std::filesystem::path best;
    std::filesystem::file_time_type bestTime{};
    for (const auto& c : candidates) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(c, ec)) continue;
        const auto t = std::filesystem::last_write_time(c, ec);
        if (ec) continue;
        if (best.empty() || t > bestTime) { best = c; bestTime = t; }
    }
    return best;
}

/* What is loaded right now, so enter_game only re-parses a changed file. */
std::filesystem::path loadedPath;
uintmax_t loadedSize = 0;
std::filesystem::file_time_type loadedTime{};

/* std::format cannot print std::u8string; keep the UTF-8 bytes in a std::string. */
std::string Utf8(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

}  // namespace

std::string InjectItems() {
    ALREADY_INJECTED = true;

    const std::filesystem::path path = getGrowtopiaItemsPath();
    if (path.empty()) {
        if (!items.empty()) return {};
        return "items.dat not found (looked in the game's cache folder under both spellings of your "
               "user folder, and in the data folder). Start the game once, or copy items.dat into "
               "C:\\canopy-proxy. Item names are unavailable until then.";
    }

    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size == 0) {
        return "items.dat not readable at '" + Utf8(path) + "' (" + ec.message()
            + "). Item names are unavailable; everything else still works.";
    }
    const auto mtime = std::filesystem::last_write_time(path, ec);

    /* Same file as last time: nothing to do (this runs on every world join). */
    if (!items.empty() && path == loadedPath && size == loadedSize && mtime == loadedTime) return {};

    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        return "items.dat could not be opened at '" + Utf8(path)
            + "'. Item names are unavailable; everything else still works.";
    }

    std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)),
                              std::istreambuf_iterator<char>());
    file.close();

    if (data.size() != size) {
        return "items.dat changed while it was being read ('" + Utf8(path)
            + "'). Item names are unavailable; nothing else is affected.";
    }

    try {
        Reader reader(data);
        const uint16_t version = reader.U16();
        const uint32_t count = reader.U32();

        std::vector<Items> parsed;
        parsed.reserve(count);

        for (uint32_t index = 0; index < count; ++index) {
            Items item{};

            const uint32_t rawId = reader.U32();
            if (rawId > 0xFFFF) {
                throw std::runtime_error("item id " + std::to_string(rawId) + " does not fit a u16");
            }
            item.id = static_cast<uint16_t>(rawId);

            reader.Skip(2);                 // flags
            item.type = reader.U8();        // action_type
            item.property = reader.U8();    // material
            item.raw_name = reader.XorString(item.id % kXorKeyLength);

            item.texture = reader.PlainString();  // texture_file_name
            reader.Skip(4);                 // texture_hash
            reader.Skip(1);                 // visual_effect
            reader.Skip(4);                 // cooking_ingredient
            item.texX = reader.U8();       // texture_x
            item.texY = reader.U8();       // texture_y
            reader.Skip(2);                 // render_type, stripey
            item.collision = reader.U8();
            item.hits = reader.U8();        // block_health
            reader.Skip(4);                 // drop_chance
            item.cloth_type = reader.U8();
            item.rarity = static_cast<short>(reader.U16());
            reader.Skip(1);                 // max_item

            reader.PlainString();           // file_name
            reader.Skip(4);                 // file_hash
            reader.Skip(4);                 // audio_volume

            for (int pet = 0; pet < 4; ++pet) {
                reader.PlainString();       // pet_name, prefix, suffix, ability
            }

            reader.Skip(4);                 // seed/tree base + overlay sprites
            reader.Skip(12);                // base color, overlay color, ingredient
            item.growTime = static_cast<int>(reader.U32());  // seconds until a tree is ripe
            reader.Skip(2);                 // unused u16
            reader.Skip(2);                 // is_rayman

            reader.PlainString();           // extra_options
            reader.PlainString();           // texture_path_2
            reader.PlainString();           // extra_option2

            reader.Skip(80);

            if (version >= 11) reader.PlainString();
            if (version >= 12) reader.Skip(13);
            if (version >= 13) reader.Skip(4);
            if (version >= 14) reader.Skip(4);
            if (version >= 15) { reader.Skip(25); reader.PlainString(); }
            if (version >= 16) reader.PlainString();
            if (version >= 17) reader.Skip(4);
            if (version >= 18) reader.Skip(4);
            if (version >= 19) reader.Skip(9);
            if (version >= 21) reader.Skip(2);
            if (version >= 22) reader.PlainString();
            if (version >= 23) reader.Skip(4);
            if (version >= 24) reader.Skip(1);
            if (version >= 25) { reader.PlainString(); reader.Skip(4); }
            if (version >= 26) reader.Skip(1);
            if (version >= 27) reader.PlainString();

            parsed.push_back(std::move(item));
        }

        items.swap(parsed);
        loadedPath = path;
        loadedSize = size;
        loadedTime = mtime;
        LOG_INFO("items.dat v{} parsed: {} items, {} of {} bytes consumed",
                 version, items.size(), reader.Position(), reader.Size());
        return "Injected " + std::to_string(items.size()) + " items from the items.dat v"
            + std::to_string(version) + " (" + Utf8(path) + ")";
    }
    catch (const std::exception& e) {
        /* Keep a previously loaded table: a half-written update must not wipe it. */
        LOG_ERROR("items.dat parse failed: {}", e.what());
        return std::string("items.dat could not be parsed: ") + e.what()
            + ". Item names are unavailable; nothing else is affected.";
    }
}
