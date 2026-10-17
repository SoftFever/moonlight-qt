#include "providertree.h"

#include <algorithm>
#include <sstream>

namespace Clipboard
{
namespace Provider
{

const char* const k_RootId = "root";

namespace
{
    constexpr size_t k_MaxSegmentBytes = 255;
    constexpr size_t k_MaxPathBytes = 4096;
    constexpr size_t k_MaxDepth = 64;
    const char* const k_FormatHeader = "moonlight-provider\t1";

    bool isValidUtf8(const std::string& s)
    {
        size_t i = 0;
        while (i < s.size()) {
            unsigned char c = static_cast<unsigned char>(s[i]);
            size_t length;
            uint32_t codePoint;
            if (c < 0x80) {
                i++;
                continue;
            }
            else if ((c & 0xE0) == 0xC0) {
                length = 2;
                codePoint = c & 0x1F;
            }
            else if ((c & 0xF0) == 0xE0) {
                length = 3;
                codePoint = c & 0x0F;
            }
            else if ((c & 0xF8) == 0xF0) {
                length = 4;
                codePoint = c & 0x07;
            }
            else {
                return false;
            }
            if (i + length > s.size()) {
                return false;
            }
            for (size_t k = 1; k < length; k++) {
                unsigned char next = static_cast<unsigned char>(s[i + k]);
                if ((next & 0xC0) != 0x80) {
                    return false;
                }
                codePoint = (codePoint << 6) | (next & 0x3F);
            }
            // Overlong forms, surrogates and values past Unicode
            if ((length == 2 && codePoint < 0x80) || (length == 3 && codePoint < 0x800) ||
                    (length == 4 && codePoint < 0x10000) || codePoint > 0x10FFFF ||
                    (codePoint >= 0xD800 && codePoint <= 0xDFFF)) {
                return false;
            }
            i += length;
        }
        return true;
    }

    // Cuts s to at most maxBytes without splitting a UTF-8 sequence
    std::string truncateUtf8(const std::string& s, size_t maxBytes)
    {
        if (s.size() <= maxBytes) {
            return s;
        }
        size_t end = maxBytes;
        while (end > 0 && (static_cast<unsigned char>(s[end]) & 0xC0) == 0x80) {
            end--;
        }
        return s.substr(0, end);
    }

    // A folder or display name the tree generates or stores: no control characters, separators
    // or ':' (which Finder shows as '/'), at most one segment long, never empty
    std::string sanitizeName(const std::string& name)
    {
        std::string result;
        for (char ch : name) {
            unsigned char c = static_cast<unsigned char>(ch);
            result += (c < 0x20 || c == 0x7F || ch == '/' || ch == ':' || ch == '\\') ? '_' : ch;
        }
        if (!isValidUtf8(result)) {
            result = "Host";
        }
        result = truncateUtf8(result, k_MaxSegmentBytes);
        if (result.empty() || result == "." || result == "..") {
            result = "Host";
        }
        return result;
    }

    std::vector<std::string> split(const std::string& s, char separator)
    {
        std::vector<std::string> parts;
        size_t start = 0;
        for (;;) {
            size_t end = s.find(separator, start);
            parts.push_back(s.substr(start, end == std::string::npos ? std::string::npos : end - start));
            if (end == std::string::npos) {
                return parts;
            }
            start = end + 1;
        }
    }

    bool parseInt(const std::string& s, int64_t* value)
    {
        if (s.empty()) {
            return false;
        }
        size_t i = s[0] == '-' ? 1 : 0;
        if (i == s.size()) {
            return false;
        }
        int64_t result = 0;
        for (; i < s.size(); i++) {
            if (s[i] < '0' || s[i] > '9' || result > (INT64_MAX - 9) / 10) {
                return false;
            }
            result = result * 10 + (s[i] - '0');
        }
        *value = s[0] == '-' ? -result : result;
        return true;
    }

    std::string publisherItemId(const std::string& publisherId)
    {
        return "p:" + publisherId;
    }

    std::string publicationItemId(const std::string& publicationId)
    {
        return "c:" + publicationId;
    }

    std::string entryItemId(const std::string& publicationId, int64_t index)
    {
        return "e:" + publicationId + ":" + std::to_string(index);
    }

    // Splits "e:<publication>:<index>"
    bool parseEntryId(const std::string& id, std::string* publicationId, int64_t* index)
    {
        if (id.compare(0, 2, "e:") != 0) {
            return false;
        }
        size_t colon = id.rfind(':');
        if (colon <= 2) {
            return false;
        }
        *publicationId = id.substr(2, colon - 2);
        return parseInt(id.substr(colon + 1), index) && *index >= 0;
    }
}

bool isValidEntryPath(const std::string& path)
{
    if (path.empty() || path.size() > k_MaxPathBytes || path[0] == '/' || !isValidUtf8(path)) {
        return false;
    }

    std::vector<std::string> segments = split(path, '/');
    if (segments.size() > k_MaxDepth) {
        return false;
    }
    for (const std::string& segment : segments) {
        if (segment.empty() || segment == "." || segment == ".." || segment.size() > k_MaxSegmentBytes) {
            return false;
        }
        for (char ch : segment) {
            unsigned char c = static_cast<unsigned char>(ch);
            if (c < 0x20 || c == 0x7F || ch == ':' || ch == '\\') {
                return false;
            }
        }
    }
    return true;
}

std::string folderNameWithCounter(const std::string& name, int n)
{
    std::string suffix = " (" + std::to_string(n) + ")";
    return truncateUtf8(name, k_MaxSegmentBytes - suffix.size()) + suffix;
}

struct Tree::Publication
{
    std::string id;
    std::string publisherId;
    std::string folderName;
    uint64_t seq = 0;
    int64_t created = 0;
    bool touched = false;
    std::vector<Entry> entries;
    std::vector<int64_t> parents; // -1 for top-level entries
    std::vector<std::string> names;
    std::vector<int64_t> childOffsets; // children of entry i: childList[childOffsets[i] .. childOffsets[i + 1])
    std::vector<int64_t> childList;
    std::vector<int64_t> topLevel;
    std::vector<uint8_t> stored;
    std::set<int64_t> enumerated;
    int64_t fileCount = 0;
    int64_t storedCount = 0;
};

struct Tree::Publisher
{
    std::string id;
    std::string displayName;
    std::string folderName;
    int64_t created = 0;
    std::vector<std::string> publications; // in publishing order
};

Tree::Tree(std::string instanceId, FoldFunction fold)
    : m_InstanceId(std::move(instanceId)),
      m_Fold(std::move(fold))
{
}

Tree::~Tree() = default;

Tree::Publication* Tree::findPublication(const std::string& id) const
{
    auto it = m_Publications.find(id);
    return it == m_Publications.end() ? nullptr : it->second.get();
}

Tree::Publisher* Tree::findPublisher(const std::string& id) const
{
    auto it = m_Publishers.find(id);
    return it == m_Publishers.end() ? nullptr : it->second.get();
}

std::string Tree::uniqueFolderName(const std::string& wanted, const std::set<std::string>& takenKeys) const
{
    std::string name = sanitizeName(wanted);
    for (int n = 2; takenKeys.count(m_Fold(name)) != 0; n++) {
        name = folderNameWithCounter(sanitizeName(wanted), n);
    }
    return name;
}

std::set<std::string> Tree::publisherFolderKeys() const
{
    std::set<std::string> keys;
    for (const auto& publisher : m_Publishers) {
        keys.insert(m_Fold(publisher.second->folderName));
    }
    return keys;
}

std::set<std::string> Tree::publicationFolderKeys(const Publisher& publisher) const
{
    std::set<std::string> keys;
    for (const std::string& id : publisher.publications) {
        keys.insert(m_Fold(findPublication(id)->folderName));
    }
    return keys;
}

void Tree::addPublisher(const std::string& publisherId, const std::string& displayName, int64_t now)
{
    if (findPublisher(publisherId) != nullptr) {
        return;
    }

    auto publisher = std::make_unique<Publisher>();
    publisher->id = publisherId;
    publisher->displayName = sanitizeName(displayName);
    publisher->folderName = uniqueFolderName(displayName, publisherFolderKeys());
    publisher->created = now;
    m_Publishers.emplace(publisherId, std::move(publisher));
    record(publisherItemId(publisherId), false);
}

bool Tree::hasPublisher(const std::string& publisherId) const
{
    return findPublisher(publisherId) != nullptr;
}

void Tree::removePublisher(const std::string& publisherId)
{
    Publisher* publisher = findPublisher(publisherId);
    if (publisher == nullptr) {
        return;
    }

    std::vector<std::string> publications = publisher->publications;
    for (const std::string& id : publications) {
        removePublication(id);
    }
    m_Publishers.erase(publisherId);
    m_Revisions.erase(publisherItemId(publisherId));
    record(publisherItemId(publisherId), true);
}

std::string Tree::validate(const std::vector<Entry>& entries, const FoldFunction& fold, std::vector<int64_t>* parents)
{
    if (entries.empty()) {
        return "empty";
    }
    if (entries.size() > k_MaxEntriesPerPublication) {
        return "too_many_entries";
    }

    std::map<std::string, int64_t> byKey;
    size_t topLevel = 0;
    parents->assign(entries.size(), -1);
    for (size_t i = 0; i < entries.size(); i++) {
        const Entry& entry = entries[i];
        if (!isValidEntryPath(entry.path) || entry.size < 0) {
            return "invalid_path";
        }
        if (!byKey.emplace(fold(entry.path), static_cast<int64_t>(i)).second) {
            return "duplicate_path";
        }

        size_t slash = entry.path.rfind('/');
        if (slash == std::string::npos) {
            topLevel++;
            continue;
        }
        auto parent = byKey.find(fold(entry.path.substr(0, slash)));
        if (parent == byKey.end() || !entries[parent->second].dir) {
            return "parent_missing";
        }
        (*parents)[i] = parent->second;
    }
    if (topLevel > k_MaxTopLevelEntries) {
        return "too_many_top_level_entries";
    }
    return std::string();
}

void Tree::index(Publication* publication)
{
    size_t count = publication->entries.size();
    publication->names.resize(count);
    publication->childOffsets.assign(count + 1, 0);
    publication->topLevel.clear();
    publication->fileCount = 0;

    for (size_t i = 0; i < count; i++) {
        const std::string& path = publication->entries[i].path;
        size_t slash = path.rfind('/');
        publication->names[i] = slash == std::string::npos ? path : path.substr(slash + 1);
        if (!publication->entries[i].dir) {
            publication->fileCount++;
        }
        int64_t parent = publication->parents[i];
        if (parent < 0) {
            publication->topLevel.push_back(static_cast<int64_t>(i));
        }
        else {
            publication->childOffsets[parent + 1]++;
        }
    }
    for (size_t i = 0; i < count; i++) {
        publication->childOffsets[i + 1] += publication->childOffsets[i];
    }

    std::vector<int64_t> fill(publication->childOffsets.begin(), publication->childOffsets.end() - 1);
    publication->childList.assign(count, 0);
    for (size_t i = 0; i < count; i++) {
        int64_t parent = publication->parents[i];
        if (parent >= 0) {
            publication->childList[fill[parent]++] = static_cast<int64_t>(i);
        }
    }

    publication->storedCount = 0;
    publication->stored.resize(count, 0);
    for (size_t i = 0; i < count; i++) {
        if (publication->entries[i].dir) {
            publication->stored[i] = 0;
        }
        else if (publication->stored[i]) {
            publication->storedCount++;
        }
    }
}

size_t Tree::totalEntries() const
{
    size_t total = 0;
    for (const auto& publication : m_Publications) {
        total += publication.second->entries.size();
    }
    return total;
}

std::string Tree::publish(const std::string& publisherId,
                          const std::string& publicationId,
                          const std::string& folderName,
                          const std::vector<Entry>& entries,
                          int64_t now)
{
    Publisher* publisher = findPublisher(publisherId);
    if (publisher == nullptr) {
        return "unknown_publisher";
    }

    if (Publication* existing = findPublication(publicationId)) {
        bool same = existing->publisherId == publisherId && existing->entries.size() == entries.size();
        for (size_t i = 0; same && i < entries.size(); i++) {
            const Entry& a = existing->entries[i];
            const Entry& b = entries[i];
            same = a.path == b.path && a.dir == b.dir && a.mtime == b.mtime && (a.dir || a.size == b.size);
        }
        return same ? std::string() : "exists";
    }

    if (publicationId.empty() || publicationId.find_first_of(":\t\n") != std::string::npos) {
        return "invalid_id";
    }

    auto publication = std::make_unique<Publication>();
    std::string error = validate(entries, m_Fold, &publication->parents);
    if (!error.empty()) {
        return error;
    }

    size_t publisherEntries = 0;
    for (const std::string& id : publisher->publications) {
        publisherEntries += findPublication(id)->entries.size();
    }
    if (publisher->publications.size() + 1 > k_MaxPublicationsPerPublisher ||
            publisherEntries + entries.size() > k_MaxEntriesPerPublisher ||
            totalEntries() + entries.size() > k_MaxEntriesTotal) {
        return "budget";
    }

    publication->id = publicationId;
    publication->publisherId = publisherId;
    publication->folderName = uniqueFolderName(folderName, publicationFolderKeys(*publisher));
    publication->seq = m_NextPublicationSeq++;
    publication->created = now;
    publication->entries = entries;
    for (Entry& entry : publication->entries) {
        if (entry.dir) {
            entry.size = 0;
        }
    }
    index(publication.get());

    Publication* added = publication.get();
    m_Publications.emplace(publicationId, std::move(publication));
    publisher->publications.push_back(publicationId);

    record(publicationItemId(publicationId), false);
    for (int64_t index : added->topLevel) {
        record(entryItemId(publicationId, index), false);
    }
    return std::string();
}

void Tree::removePublication(const std::string& id)
{
    Publication* publication = findPublication(id);
    if (publication == nullptr) {
        return;
    }

    // Everything the system may know: the working-set entries, then the folder
    for (size_t i = 0; i < publication->entries.size(); i++) {
        if (inWorkingSet(*publication, static_cast<int64_t>(i))) {
            record(entryItemId(id, static_cast<int64_t>(i)), true);
        }
    }
    record(publicationItemId(id), true);

    if (Publisher* publisher = findPublisher(publication->publisherId)) {
        auto& list = publisher->publications;
        list.erase(std::remove(list.begin(), list.end(), id), list.end());
    }
    m_Publications.erase(id);
    forgetRevisions(publicationItemId(id));
    forgetRevisions("e:" + id + ":");
}

bool Tree::retire(const std::string& publicationId, bool outstanding)
{
    Publication* publication = findPublication(publicationId);
    if (publication == nullptr) {
        return true;
    }
    if (publication->touched || outstanding) {
        return false;
    }
    removePublication(publicationId);
    return true;
}

void Tree::withdraw(const std::string& publicationId)
{
    removePublication(publicationId);
}

std::vector<std::string> Tree::publicationsOf(const std::string& publisherId) const
{
    Publisher* publisher = findPublisher(publisherId);
    return publisher != nullptr ? publisher->publications : std::vector<std::string>();
}

bool Tree::hasPublication(const std::string& publicationId) const
{
    return findPublication(publicationId) != nullptr;
}

std::string Tree::publisherOf(const std::string& publicationId) const
{
    Publication* publication = findPublication(publicationId);
    return publication != nullptr ? publication->publisherId : std::string();
}

const std::vector<Entry>* Tree::entriesOf(const std::string& publicationId) const
{
    Publication* publication = findPublication(publicationId);
    return publication != nullptr ? &publication->entries : nullptr;
}

bool Tree::touch(const std::string& publicationId)
{
    Publication* publication = findPublication(publicationId);
    if (publication == nullptr || publication->touched) {
        return false;
    }
    publication->touched = true;
    return true;
}

bool Tree::isTouched(const std::string& publicationId) const
{
    Publication* publication = findPublication(publicationId);
    return publication != nullptr && publication->touched;
}

bool Tree::markStored(const std::string& publicationId, int64_t entryIndex)
{
    Publication* publication = findPublication(publicationId);
    if (publication == nullptr || entryIndex < 0 || entryIndex >= static_cast<int64_t>(publication->entries.size()) ||
            publication->entries[entryIndex].dir || publication->stored[entryIndex]) {
        return false;
    }
    publication->stored[entryIndex] = 1;
    publication->storedCount++;
    return publication->storedCount == publication->fileCount;
}

bool Tree::isStored(const std::string& publicationId, int64_t entryIndex) const
{
    Publication* publication = findPublication(publicationId);
    return publication != nullptr && entryIndex >= 0 && entryIndex < static_cast<int64_t>(publication->entries.size()) &&
           publication->stored[entryIndex];
}

bool Tree::isFullyStored(const std::string& publicationId) const
{
    Publication* publication = findPublication(publicationId);
    return publication != nullptr && publication->storedCount == publication->fileCount;
}

void Tree::clearStored(const std::string& publicationId, int64_t entryIndex)
{
    Publication* publication = findPublication(publicationId);
    if (publication != nullptr && entryIndex >= 0 && entryIndex < static_cast<int64_t>(publication->entries.size()) &&
            publication->stored[entryIndex]) {
        publication->stored[entryIndex] = 0;
        publication->storedCount--;
    }
}

std::string Tree::versioned(const std::string& id) const
{
    auto it = m_Revisions.find(id);
    return it == m_Revisions.end() ? id : id + ":r" + std::to_string(it->second);
}

void Tree::forgetRevisions(const std::string& prefix)
{
    for (auto it = m_Revisions.lower_bound(prefix); it != m_Revisions.end() && it->first.compare(0, prefix.size(), prefix) == 0;) {
        it = m_Revisions.erase(it);
    }
}

bool Tree::restore(const std::string& id)
{
    if (!item(id)) {
        return false;
    }
    m_Revisions[id]++;
    record(id, false);
    return true;
}

bool Tree::markRestorePending(const std::string& id)
{
    if (!item(id)) {
        return false;
    }
    m_PendingRestores[id] = PendingRestore();
    return true;
}

void Tree::armRestore(const std::string& id, int64_t dueAt)
{
    auto it = m_PendingRestores.find(id);
    if (it != m_PendingRestores.end() && !it->second.reported) {
        it->second.dueAt = dueAt;
    }
}

void Tree::armUnarmedRestores(int64_t dueAt)
{
    for (auto& pending : m_PendingRestores) {
        if (pending.second.dueAt == 0) {
            pending.second.dueAt = dueAt;
        }
    }
}

bool Tree::restoreDue(int64_t now, int64_t followUpDelay)
{
    bool reported = false;
    for (auto it = m_PendingRestores.begin(); it != m_PendingRestores.end();) {
        PendingRestore& pending = it->second;
        if (pending.dueAt == 0 || pending.dueAt > now) {
            ++it;
            continue;
        }
        if (!restore(it->first) || pending.reported) {
            it = m_PendingRestores.erase(it);
            reported = true;
            continue;
        }
        pending.reported = true;
        pending.dueAt = now + followUpDelay;
        reported = true;
        ++it;
    }
    return reported;
}

int64_t Tree::nextRestoreDue() const
{
    int64_t next = 0;
    for (const auto& pending : m_PendingRestores) {
        if (pending.second.dueAt != 0 && (next == 0 || pending.second.dueAt < next)) {
            next = pending.second.dueAt;
        }
    }
    return next;
}

void Tree::clearAllStored()
{
    for (auto& publication : m_Publications) {
        std::fill(publication.second->stored.begin(), publication.second->stored.end(), 0);
        publication.second->storedCount = 0;
    }
}

ItemInfo Tree::publisherItem(const Publisher& publisher) const
{
    ItemInfo info;
    info.id = publisherItemId(publisher.id);
    info.parentId = k_RootId;
    info.filename = publisher.folderName;
    info.kind = Kind::Publisher;
    info.mtime = publisher.created;
    info.childCount = static_cast<int64_t>(publisher.publications.size());
    info.version = versioned(info.id);
    return info;
}

ItemInfo Tree::publicationItem(const Publication& publication) const
{
    ItemInfo info;
    info.id = publicationItemId(publication.id);
    info.parentId = publisherItemId(publication.publisherId);
    info.filename = publication.folderName;
    info.kind = Kind::Publication;
    info.mtime = publication.created;
    info.childCount = static_cast<int64_t>(publication.topLevel.size());
    info.version = versioned(info.id);
    info.publicationId = publication.id;
    return info;
}

ItemInfo Tree::entryItem(const Publication& publication, int64_t index) const
{
    const Entry& entry = publication.entries[index];
    int64_t parent = publication.parents[index];

    ItemInfo info;
    info.id = entryItemId(publication.id, index);
    info.parentId = parent < 0 ? publicationItemId(publication.id) : entryItemId(publication.id, parent);
    info.filename = publication.names[index];
    info.kind = Kind::Entry;
    info.dir = entry.dir;
    info.size = entry.dir ? 0 : entry.size;
    info.mtime = entry.mtime;
    info.childCount = entry.dir ? publication.childOffsets[index + 1] - publication.childOffsets[index] : 0;
    info.version = versioned(info.id);
    info.publicationId = publication.id;
    info.entryIndex = index;
    return info;
}

std::optional<ItemInfo> Tree::item(const std::string& id) const
{
    if (id == k_RootId) {
        ItemInfo info;
        info.id = k_RootId;
        info.parentId = k_RootId;
        info.kind = Kind::Root;
        info.childCount = static_cast<int64_t>(m_Publishers.size());
        info.version = versioned(k_RootId);
        return info;
    }
    if (id.compare(0, 2, "p:") == 0) {
        Publisher* publisher = findPublisher(id.substr(2));
        return publisher != nullptr ? std::optional<ItemInfo>(publisherItem(*publisher)) : std::nullopt;
    }
    if (id.compare(0, 2, "c:") == 0) {
        Publication* publication = findPublication(id.substr(2));
        return publication != nullptr ? std::optional<ItemInfo>(publicationItem(*publication)) : std::nullopt;
    }

    std::string publicationId;
    int64_t index;
    if (parseEntryId(id, &publicationId, &index)) {
        Publication* publication = findPublication(publicationId);
        if (publication != nullptr && index < static_cast<int64_t>(publication->entries.size())) {
            return entryItem(*publication, index);
        }
    }
    return std::nullopt;
}

bool Tree::children(const std::string& containerId, const std::string& cursor, Page* page) const
{
    page->items.clear();
    page->nextCursor.clear();

    int64_t offset = 0;
    if (!cursor.empty() && (!parseInt(cursor, &offset) || offset < 0)) {
        return false;
    }

    // The container's children as a count and an accessor, so pages never copy the whole list
    int64_t count = 0;
    std::function<ItemInfo(int64_t)> childAt;
    std::vector<const Publisher*> publishers;

    if (containerId == k_RootId) {
        for (const auto& publisher : m_Publishers) {
            publishers.push_back(publisher.second.get());
        }
        count = static_cast<int64_t>(publishers.size());
        childAt = [&](int64_t i) { return publisherItem(*publishers[i]); };
    }
    else if (containerId.compare(0, 2, "p:") == 0) {
        Publisher* publisher = findPublisher(containerId.substr(2));
        if (publisher == nullptr) {
            return false;
        }
        count = static_cast<int64_t>(publisher->publications.size());
        childAt = [&, publisher](int64_t i) { return publicationItem(*findPublication(publisher->publications[i])); };
    }
    else if (containerId.compare(0, 2, "c:") == 0) {
        Publication* publication = findPublication(containerId.substr(2));
        if (publication == nullptr) {
            return false;
        }
        count = static_cast<int64_t>(publication->topLevel.size());
        childAt = [&, publication](int64_t i) { return entryItem(*publication, publication->topLevel[i]); };
    }
    else {
        std::string publicationId;
        int64_t index;
        Publication* publication = nullptr;
        if (parseEntryId(containerId, &publicationId, &index)) {
            publication = findPublication(publicationId);
        }
        if (publication == nullptr || index >= static_cast<int64_t>(publication->entries.size()) ||
                !publication->entries[index].dir) {
            return false;
        }
        int64_t first = publication->childOffsets[index];
        count = publication->childOffsets[index + 1] - first;
        childAt = [&, publication, first](int64_t i) { return entryItem(*publication, publication->childList[first + i]); };
    }

    int64_t end = std::min<int64_t>(count, offset + static_cast<int64_t>(k_PageSize));
    for (int64_t i = offset; i < end; i++) {
        page->items.push_back(childAt(i));
    }
    if (end < count) {
        page->nextCursor = std::to_string(end);
    }
    return true;
}

void Tree::noteEnumerated(const std::string& containerId)
{
    std::string publicationId;
    int64_t index;
    if (!parseEntryId(containerId, &publicationId, &index)) {
        return;
    }
    Publication* publication = findPublication(publicationId);
    if (publication != nullptr && index < static_cast<int64_t>(publication->entries.size()) &&
            publication->entries[index].dir) {
        publication->enumerated.insert(index);
    }
}

bool Tree::inWorkingSet(const Publication& publication, int64_t index) const
{
    int64_t parent = publication.parents[index];
    return parent < 0 || publication.enumerated.count(parent) != 0;
}

void Tree::workingSet(const std::string& cursor, Page* page) const
{
    page->items.clear();
    page->nextCursor.clear();

    // The cursor is "<publication seq>:<entry index>", where index -1 is the publication folder;
    // the first page also carries every publisher folder
    uint64_t startSeq = 0;
    int64_t startIndex = -1;
    if (cursor.empty()) {
        for (const auto& publisher : m_Publishers) {
            page->items.push_back(publisherItem(*publisher.second));
        }
    }
    else {
        std::vector<std::string> parts = split(cursor, ':');
        int64_t seq;
        if (parts.size() != 2 || !parseInt(parts[0], &seq) || !parseInt(parts[1], &startIndex) || seq < 0) {
            return;
        }
        startSeq = static_cast<uint64_t>(seq);
    }

    std::vector<const Publication*> ordered;
    for (const auto& publication : m_Publications) {
        if (publication.second->seq >= startSeq) {
            ordered.push_back(publication.second.get());
        }
    }
    std::sort(ordered.begin(), ordered.end(), [](const Publication* a, const Publication* b) {
        return a->seq < b->seq;
    });

    for (const Publication* publication : ordered) {
        int64_t index = publication->seq == startSeq ? startIndex : -1;
        for (; index < static_cast<int64_t>(publication->entries.size()); index++) {
            if (page->items.size() >= k_PageSize) {
                page->nextCursor = std::to_string(publication->seq) + ":" + std::to_string(index);
                return;
            }
            if (index < 0) {
                page->items.push_back(publicationItem(*publication));
            }
            else if (inWorkingSet(*publication, index)) {
                page->items.push_back(entryItem(*publication, index));
            }
        }
    }
}

void Tree::record(const std::string& id, bool deleted)
{
    m_Changes.push_back({ ++m_LastSeq, id, deleted });
    while (m_Changes.size() > k_MaxRetainedChanges) {
        m_Changes.pop_front();
    }
}

std::string Tree::currentAnchor() const
{
    return m_InstanceId + ":" + std::to_string(m_LastSeq);
}

Changes Tree::changesSince(const std::string& anchor) const
{
    Changes changes;

    size_t colon = anchor.rfind(':');
    int64_t seq;
    if (colon == std::string::npos || anchor.substr(0, colon) != m_InstanceId ||
            !parseInt(anchor.substr(colon + 1), &seq) || seq < 0 || static_cast<uint64_t>(seq) > m_LastSeq) {
        changes.expired = true;
        return changes;
    }

    uint64_t from = static_cast<uint64_t>(seq);
    if (from < m_LastSeq && (m_Changes.empty() || m_Changes.front().seq > from + 1)) {
        changes.expired = true;
        return changes;
    }

    // Each item's last change in the batch is what counts: an item removed and then created
    // again (a publisher whose connection ended empty and came back) must end up present, and the
    // observer applies all of a batch's deletions and updates together
    uint64_t last = from;
    size_t reported = 0;
    std::vector<const Change*> batch;
    std::map<std::string, size_t> lastIndex;
    for (const Change& change : m_Changes) {
        if (change.seq <= from) {
            continue;
        }
        if (reported >= k_PageSize) {
            changes.moreComing = true;
            break;
        }
        lastIndex[change.id] = batch.size();
        batch.push_back(&change);
        last = change.seq;
        reported++;
    }
    for (size_t i = 0; i < batch.size(); i++) {
        const Change& change = *batch[i];
        if (lastIndex[change.id] != i) {
            continue;
        }
        if (change.deleted) {
            changes.deleted.push_back(change.id);
        }
        else if (std::optional<ItemInfo> info = item(change.id)) {
            changes.updated.push_back(*info);
        }
    }
    changes.anchor = m_InstanceId + ":" + std::to_string(last);
    return changes;
}

std::string Tree::serialize() const
{
    std::ostringstream out;
    out << k_FormatHeader << "\n";
    out << "S\t" << m_InstanceId << "\t" << m_LastSeq << "\t" << m_NextPublicationSeq << "\n";
    for (const auto& item : m_Publishers) {
        const Publisher& publisher = *item.second;
        out << "P\t" << publisher.id << "\t" << publisher.created << "\t" << publisher.folderName << "\t"
            << publisher.displayName << "\n";
    }

    std::vector<const Publication*> ordered;
    for (const auto& publication : m_Publications) {
        ordered.push_back(publication.second.get());
    }
    std::sort(ordered.begin(), ordered.end(), [](const Publication* a, const Publication* b) {
        return a->seq < b->seq;
    });
    for (const Publication* publication : ordered) {
        out << "C\t" << publication->id << "\t" << publication->publisherId << "\t" << publication->seq << "\t"
            << publication->created << "\t" << (publication->touched ? 1 : 0) << "\t" << publication->folderName << "\n";
        for (size_t i = 0; i < publication->entries.size(); i++) {
            const Entry& entry = publication->entries[i];
            out << "E\t" << (entry.dir ? 1 : 0) << "\t" << entry.size << "\t" << entry.mtime << "\t"
                << static_cast<int>(publication->stored[i]) << "\t" << entry.path << "\n";
        }
        for (int64_t index : publication->enumerated) {
            out << "X\t" << index << "\n";
        }
    }
    for (const auto& revision : m_Revisions) {
        out << "V\t" << revision.first << "\t" << revision.second << "\n";
    }
    for (const Change& change : m_Changes) {
        out << "L\t" << change.seq << "\t" << (change.deleted ? 1 : 0) << "\t" << change.id << "\n";
    }
    for (const auto& pending : m_PendingRestores) {
        out << "R\t" << pending.first << "\t" << (pending.second.reported ? 1 : 0) << "\t" << pending.second.dueAt << "\n";
    }
    return out.str();
}

bool Tree::parse(const std::string& data)
{
    m_Publishers.clear();
    m_Publications.clear();
    m_Changes.clear();
    m_Revisions.clear();
    m_PendingRestores.clear();
    m_NextPublicationSeq = 1;

    auto fail = [this] {
        m_Publishers.clear();
        m_Publications.clear();
        return false;
    };

    std::vector<std::string> lines = split(data, '\n');
    if (lines.empty() || lines[0] != k_FormatHeader) {
        return fail();
    }

    Publication* current = nullptr;
    std::vector<uint8_t> stored;
    std::string instanceId;
    uint64_t savedSeq = 0;
    uint64_t savedNextPublicationSeq = 1;
    std::map<std::string, uint32_t> revisions;
    std::deque<Change> changes;
    std::map<std::string, PendingRestore> pendingRestores;
    auto finishPublication = [&]() -> bool {
        if (current == nullptr) {
            return true;
        }
        if (!validate(current->entries, m_Fold, &current->parents).empty()) {
            return false;
        }
        current->stored = stored;
        index(current);
        std::set<int64_t> enumerated;
        for (int64_t index : current->enumerated) {
            if (index < static_cast<int64_t>(current->entries.size()) && current->entries[index].dir) {
                enumerated.insert(index);
            }
        }
        current->enumerated = enumerated;
        current = nullptr;
        return true;
    };

    for (size_t l = 1; l < lines.size(); l++) {
        const std::string& line = lines[l];
        if (line.empty()) {
            continue;
        }
        std::vector<std::string> fields = split(line, '\t');
        const std::string& tag = fields[0];
        if (tag == "S" && (fields.size() == 3 || fields.size() == 4)) {
            int64_t lastSeq, nextPublication = 1;
            if (fields[1].empty() || fields[1].find(':') != std::string::npos || !parseInt(fields[2], &lastSeq) || lastSeq < 0 ||
                    (fields.size() == 4 && (!parseInt(fields[3], &nextPublication) || nextPublication < 1))) {
                return fail();
            }
            instanceId = fields[1];
            savedSeq = static_cast<uint64_t>(lastSeq);
            // Working-set cursors name publications by sequence number, so a number is never reused
            savedNextPublicationSeq = static_cast<uint64_t>(nextPublication);
        }
        else if (tag == "P" && fields.size() == 5) {
            auto publisher = std::make_unique<Publisher>();
            publisher->id = fields[1];
            if (!parseInt(fields[2], &publisher->created) || publisher->id.empty() || findPublisher(publisher->id) != nullptr) {
                return fail();
            }
            publisher->folderName = sanitizeName(fields[3]);
            publisher->displayName = sanitizeName(fields[4]);
            m_Publishers.emplace(publisher->id, std::move(publisher));
        }
        else if (tag == "C" && fields.size() == 7) {
            if (!finishPublication()) {
                return fail();
            }
            auto publication = std::make_unique<Publication>();
            int64_t seq, touched;
            publication->id = fields[1];
            publication->publisherId = fields[2];
            Publisher* publisher = findPublisher(publication->publisherId);
            if (publisher == nullptr || publication->id.empty() || findPublication(publication->id) != nullptr ||
                    !parseInt(fields[3], &seq) || seq <= 0 || !parseInt(fields[4], &publication->created) ||
                    !parseInt(fields[5], &touched)) {
                return fail();
            }
            publication->seq = static_cast<uint64_t>(seq);
            publication->touched = touched != 0;
            publication->folderName = sanitizeName(fields[6]);
            m_NextPublicationSeq = std::max<uint64_t>(m_NextPublicationSeq, publication->seq + 1);
            publisher->publications.push_back(publication->id);
            current = publication.get();
            stored.clear();
            m_Publications.emplace(current->id, std::move(publication));
        }
        else if (tag == "E" && fields.size() == 6 && current != nullptr) {
            Entry entry;
            int64_t dir, storedFlag;
            if (!parseInt(fields[1], &dir) || !parseInt(fields[2], &entry.size) || !parseInt(fields[3], &entry.mtime) ||
                    !parseInt(fields[4], &storedFlag)) {
                return fail();
            }
            entry.dir = dir != 0;
            entry.path = fields[5];
            current->entries.push_back(entry);
            stored.push_back(storedFlag != 0 ? 1 : 0);
        }
        else if (tag == "L" && fields.size() == 4) {
            int64_t seq, deleted;
            if (!parseInt(fields[1], &seq) || seq <= 0 || !parseInt(fields[2], &deleted) || fields[3].empty() ||
                    (!changes.empty() && static_cast<uint64_t>(seq) <= changes.back().seq)) {
                return fail();
            }
            changes.push_back({ static_cast<uint64_t>(seq), fields[3], deleted != 0 });
        }
        else if (tag == "R" && fields.size() == 4 && !fields[1].empty()) {
            int64_t reported, dueAt;
            if (!parseInt(fields[2], &reported) || !parseInt(fields[3], &dueAt) || dueAt < 0) {
                return fail();
            }
            PendingRestore pending;
            pending.reported = reported != 0;
            pending.dueAt = dueAt;
            pendingRestores[fields[1]] = pending;
        }
        else if (tag == "V" && fields.size() == 3) {
            int64_t revision;
            if (!parseInt(fields[2], &revision) || revision <= 0 || revision > UINT32_MAX) {
                return fail();
            }
            revisions[fields[1]] = static_cast<uint32_t>(revision);
        }
        else if (tag == "X" && fields.size() == 2 && current != nullptr) {
            int64_t index;
            if (!parseInt(fields[1], &index) || index < 0) {
                return fail();
            }
            current->enumerated.insert(index);
        }
        else {
            return fail();
        }
    }
    if (!finishPublication()) {
        return fail();
    }

    m_NextPublicationSeq = std::max(m_NextPublicationSeq, savedNextPublicationSeq);
    if (!instanceId.empty() && (changes.empty() || changes.back().seq <= savedSeq)) {
        m_InstanceId = instanceId;
        m_LastSeq = savedSeq;
        m_Changes = changes;
        while (m_Changes.size() > k_MaxRetainedChanges) {
            m_Changes.pop_front();
        }
    }
    for (const auto& revision : revisions) {
        if (item(revision.first)) {
            m_Revisions.insert(revision);
        }
    }
    for (const auto& pending : pendingRestores) {
        if (item(pending.first)) {
            m_PendingRestores.insert(pending);
        }
    }

    // Publications keep the order they were published in
    for (auto& publisher : m_Publishers) {
        auto& list = publisher.second->publications;
        std::sort(list.begin(), list.end(), [this](const std::string& a, const std::string& b) {
            return findPublication(a)->seq < findPublication(b)->seq;
        });
    }
    return true;
}

}
}
