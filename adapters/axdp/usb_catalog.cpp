#include "usb_catalog.hpp"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace axent::axdp {
namespace {
using Row = std::vector<std::string>;

// Handle quoted commas, line breaks and escaped quotes. Unbalanced quoting
// is rejected before the previous catalog is replaced.
bool read_row(std::string_view& input, Row& row) {
    row.clear();
    if (input.empty())
        return false;
    for (;;) {
        std::string field;
        if (!input.empty() && input.front() == '"') {
            input.remove_prefix(1);
            for (;;) {
                const auto quote = input.find('"');
                if (quote == input.npos)
                    throw std::runtime_error("unterminated quoted CSV field");
                field.append(input.substr(0, quote));
                input.remove_prefix(quote + 1);
                if (input.empty() || input.front() != '"')
                    break;
                field.push_back('"');
                input.remove_prefix(1);
            }
        } else {
            const auto end = input.find_first_of(",\r\n\"");
            const auto count = std::min(end, input.size());
            field.assign(input.substr(0, count));
            input.remove_prefix(count);
        }
        row.push_back(std::move(field));
        if (input.empty())
            return true;
        const char separator = input.front();
        input.remove_prefix(1);
        if (separator == '\n')
            return true;
        if (separator == '\r') {
            if (!input.empty() && input.front() == '\n')
                input.remove_prefix(1);
            return true;
        }
        if (separator != ',')
            throw std::runtime_error("invalid CSV separator");
    }
}

int usb_id(std::string_view text) {
    const auto start = text.find_first_not_of(" \t");
    if (start == text.npos)
        throw std::runtime_error("empty USB ID in AXDP catalog");
    text = text.substr(start, text.find_last_not_of(" \t") - start + 1);
    int id = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), id);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
        (id != -1 && (id < 0 || id > 65535)))
        throw std::runtime_error("invalid decimal USB ID in AXDP catalog");
    return id;
}

ModelIndex parse(std::string_view csv) {
    if (csv.substr(0, 3) == "\xef\xbb\xbf")
        csv.remove_prefix(3);
    Row header;
    read_row(csv, header);
    const auto column = [&](const char* name, bool required) {
        const auto it = std::find(header.begin(), header.end(), name);
        if ((required && it == header.end()) || std::count(header.begin(), header.end(), name) > 1) {
            throw std::runtime_error(std::string("missing or duplicate AXDP catalog column: ") + name);
        }
        return static_cast<std::size_t>(it - header.begin());
    };
    const auto vid = column("vendorId", true);
    const auto pid = column("productId", true);
    const auto model = column("model", false);
    ModelIndex index;
    Row fields;
    while (read_row(csv, fields)) {
        if (fields.size() == 1 && fields.front().empty())
            continue;
        if (fields.size() != header.size())
            throw std::runtime_error("AXDP catalog row width differs from header");
        const int vendor = usb_id(fields[vid]), product = usb_id(fields[pid]);
        if (vendor == -1 && product == -1)
            continue;
        if (vendor == -1 || product == -1)
            throw std::runtime_error("incomplete AXDP catalog placeholder");
        auto& models = index[{static_cast<std::uint16_t>(vendor), static_cast<std::uint16_t>(product)}];
        if (model < fields.size() && !fields[model].empty())
            models.insert(fields[model]);
    }
    return index;
}
} // namespace

const ModelIndex& UsbCatalog::load(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file)
        throw std::runtime_error("cannot read AXDP devices CSV");
    std::string contents(std::istreambuf_iterator<char>{file}, {});
    if (file.bad() || contents.empty())
        throw std::runtime_error("empty or unreadable AXDP devices CSV");
    if (contents != content_) {
        auto parsed = parse(contents);
        models_.swap(parsed);
        content_.swap(contents);
    }
    return models_;
}

} // namespace axent::axdp
