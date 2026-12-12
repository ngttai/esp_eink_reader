#include "cover.hpp"

#include <cstring>
#include <map>

#include "reader_core/util.hpp"
#include "reader_core/xml.hpp"
#include "reader_core/zip.hpp"

namespace books {
namespace {

constexpr size_t MAX_PICTURE = 1536 * 1024;

const char *value_of(const rc::XmlAttr *a, size_t n, const char *name)
{
    for (size_t i = 0; i < n; ++i) {
        if (std::strcmp(a[i].name, name) == 0) {
            return a[i].value;
        }
    }
    return nullptr;
}

struct Container : rc::XmlHandler {
    std::string opf;
    void onStart(const char *name, const rc::XmlAttr *a, size_t n, bool) override
    {
        const char *path = std::strcmp(name, "rootfile") == 0 ? value_of(a, n, "full-path") : nullptr;
        if (path != nullptr && opf.empty()) {
            opf = path;
        }
    }
    void onEnd(const char *) override {}
    void onText(const char *, size_t) override {}
};

struct Package : rc::XmlHandler {
    std::string cover_id;   // <meta name="cover" content="id">
    std::string cover_href; // item with properties="cover-image"
    std::map<std::string, std::string> pictures;
    void onStart(const char *name, const rc::XmlAttr *a, size_t n, bool) override
    {
        if (std::strcmp(name, "meta") == 0) {
            const char *meta = value_of(a, n, "name");
            const char *content = value_of(a, n, "content");
            if (meta != nullptr && content != nullptr && std::strcmp(meta, "cover") == 0) {
                cover_id = content;
            }
        } else if (std::strcmp(name, "item") == 0) {
            const char *id = value_of(a, n, "id");
            const char *href = value_of(a, n, "href");
            const char *type = value_of(a, n, "media-type");
            const char *properties = value_of(a, n, "properties");
            if (href == nullptr || type == nullptr || std::strncmp(type, "image/", 6) != 0) {
                return;
            }
            if (properties != nullptr && std::strstr(properties, "cover-image") != nullptr) {
                cover_href = href;
            }
            if (id != nullptr && pictures.size() < 512) {
                pictures[id] = href;
            }
        }
    }
    void onEnd(const char *) override {}
    void onText(const char *, size_t) override {}
};

bool parse(rc::ZipArchive &zip, const std::string &name, rc::XmlHandler &handler)
{
    std::string xml;
    const int at = zip.find(name);
    if (at < 0 || !zip.readEntry(at, xml, 512 * 1024)) {
        return false;
    }
    rc::XmlParser parser(handler);
    parser.feed(xml.data(), xml.size());
    parser.finish();
    return true;
}

} // namespace

bool epub_entry(const std::string &path, const std::string &entry, std::string &bytes)
{
    rc::ZipArchive zip;
    if (!zip.open(path)) {
        return false;
    }
    const int at = zip.find(entry);
    return at >= 0 && zip.readEntry(at, bytes, MAX_PICTURE);
}

bool epub_cover(const std::string &path, std::string &bytes)
{
    rc::ZipArchive zip;
    Container container;
    Package package;
    if (!zip.open(path) || !parse(zip, "META-INF/container.xml", container) || !parse(zip, container.opf, package)) {
        return false;
    }
    std::string href = package.cover_href;
    if (href.empty()) {
        const auto it = package.pictures.find(package.cover_id);
        if (it != package.pictures.end()) {
            href = it->second;
        }
    }
    for (const auto &picture : package.pictures) {
        if (href.empty() && rc::toLowerAscii(picture.first + picture.second).find("cover") != std::string::npos) {
            href = picture.second;
        }
    }
    if (href.empty()) {
        return false;
    }
    const int at = zip.find(rc::resolveRelPath(container.opf, rc::percentDecode(href)));
    return at >= 0 && zip.readEntry(at, bytes, MAX_PICTURE);
}

} // namespace books
