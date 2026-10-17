#pragma once

// The catalogue the File Provider extension serves: which stream processes (publishers) have
// published which host file copies (publications), the items Finder sees for them, the working
// set and its change log, and the extension's persisted state. Plain C++17 with no Qt and no OS
// calls, so the extension can link it and the client tests can exercise it.
//
// Item identifiers: "root", "p:<publisherId>", "c:<publicationId>" and
// "e:<publicationId>:<entry index>". The extension maps "root" to the system's root container.

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace Clipboard
{
namespace Provider
{
    constexpr size_t k_MaxEntriesPerPublication = 100000;
    constexpr size_t k_MaxTopLevelEntries = 1000;
    constexpr size_t k_MaxPublicationsPerPublisher = 32;
    constexpr size_t k_MaxEntriesPerPublisher = 150000;
    constexpr size_t k_MaxEntriesTotal = 250000;
    constexpr size_t k_PageSize = 500;
    constexpr size_t k_MaxRetainedChanges = 10000;

    extern const char* const k_RootId;

    struct Entry
    {
        std::string path; // relative, '/'-separated, as it appears under the publication folder
        int64_t size = 0;
        int64_t mtime = 0; // seconds since the epoch
        bool dir = false;
    };

    enum class Kind
    {
        Root,
        Publisher,
        Publication,
        Entry,
    };

    struct ItemInfo
    {
        std::string id;
        std::string parentId;
        std::string filename;
        Kind kind = Kind::Root;
        bool dir = true;
        int64_t size = 0;       // files only
        int64_t mtime = 0;      // seconds; folders carry their creation time
        int64_t childCount = 0; // directories only
        std::string version;    // changes only when the item does
        std::string publicationId;
        int64_t entryIndex = -1;
    };

    // A page of items; nextCursor is empty after the last page
    struct Page
    {
        std::vector<ItemInfo> items;
        std::string nextCursor;
    };

    struct Changes
    {
        bool expired = false;
        std::vector<ItemInfo> updated;
        std::vector<std::string> deleted;
        std::string anchor;
        bool moreComing = false;
    };

    // Folds a name for the case- and normalisation-insensitive comparisons of the Mac's volumes
    using FoldFunction = std::function<std::string(const std::string&)>;

    // Rules for a path inside a publication: relative, no empty, "." or ".." segments, no control
    // characters, ':' or '\', valid UTF-8, segments of at most 255 bytes, at most 64 levels and
    // 4096 bytes in total
    bool isValidEntryPath(const std::string& path);

    // name with a " (n)" suffix within the 255-byte segment limit, for folder names
    std::string folderNameWithCounter(const std::string& name, int n);

    class Tree
    {
    public:
        // instanceId names this catalogue's change history: anchors from another history expire.
        // A parsed catalogue keeps the history it was saved with.
        Tree(std::string instanceId, FoldFunction fold);
        ~Tree();

        Tree(const Tree&) = delete;
        Tree& operator=(const Tree&) = delete;

        // Creates the publisher's folder, named after displayName and unique among the root's
        // children; does nothing when the publisher exists
        void addPublisher(const std::string& publisherId, const std::string& displayName, int64_t now);
        bool hasPublisher(const std::string& publisherId) const;
        void removePublisher(const std::string& publisherId);

        // Adds a publication under its publisher. Empty on success, otherwise a reason: an invalid
        // or duplicate path, a child before its parent, too many entries or top-level entries,
        // a budget exceeded, or an id already used with other entries. Publishing the same id with
        // the same entries again succeeds without change.
        std::string publish(const std::string& publisherId,
                            const std::string& publicationId,
                            const std::string& folderName,
                            const std::vector<Entry>& entries,
                            int64_t now);

        // Removes the publication if it is untouched and nothing is outstanding for it
        bool retire(const std::string& publicationId, bool outstanding);

        // Removes the publication unconditionally
        void withdraw(const std::string& publicationId);

        std::vector<std::string> publicationsOf(const std::string& publisherId) const;
        bool hasPublication(const std::string& publicationId) const;
        std::string publisherOf(const std::string& publicationId) const;
        const std::vector<Entry>* entriesOf(const std::string& publicationId) const;

        // True when the publication was untouched before
        bool touch(const std::string& publicationId);
        bool isTouched(const std::string& publicationId) const;

        // Records that a file entry has a backing copy; true when this completes the publication
        bool markStored(const std::string& publicationId, int64_t entryIndex);
        bool isStored(const std::string& publicationId, int64_t entryIndex) const;
        bool isFullyStored(const std::string& publicationId) const;
        // Forgets a backing copy that turned out to be missing
        void clearStored(const std::string& publicationId, int64_t entryIndex);
        // Forgets every backing copy, before they are counted again from the files on disk
        void clearAllStored();

        std::optional<ItemInfo> item(const std::string& id) const;

        // Gives an item a new version and reports it changed, so the system puts back an item
        // that was deleted on disk; false for an unknown item
        bool restore(const std::string& id);

        // Restoring a deleted item. An update the system takes in before it has applied the
        // deletion is lost, so a restore is only marked while the deletion is being answered and
        // armed once the answer has returned; when due it is reported, and reported once more a
        // while later in case the first report came too early. Every step is saved with the
        // catalogue, so a restarted extension carries on where the previous one stopped.
        // Times are milliseconds since the epoch
        bool markRestorePending(const std::string& id);
        void armRestore(const std::string& id, int64_t dueAt);
        // Arms the restores whose deletion answer was never known to return (the extension
        // stopped in between)
        void armUnarmedRestores(int64_t dueAt);
        // Reports the restores due at now; true when anything was reported
        bool restoreDue(int64_t now, int64_t followUpDelay);
        // When the next armed restore is due, or 0 when none is
        int64_t nextRestoreDue() const;

        // Children of a container, k_PageSize at a time, from a cursor returned by an earlier page
        // ("" for the first). False when the id is not a container.
        bool children(const std::string& containerId, const std::string& cursor, Page* page) const;

        // Records that the system listed a directory entry, which puts its children in the
        // working set
        void noteEnumerated(const std::string& containerId);

        // The working set: publisher and publication folders, top-level entries, and the
        // children of every enumerated directory
        void workingSet(const std::string& cursor, Page* page) const;

        std::string currentAnchor() const;
        Changes changesSince(const std::string& anchor) const;

        // The catalogue with its retained change history, so every anchor the system held when
        // the extension stopped is still valid after a parse (an expired anchor makes the system
        // re-enumerate in the background, and it ingests nothing new until it has)
        std::string serialize() const;
        // Replaces the content with a serialized state; false (and empty) when it does not parse
        bool parse(const std::string& data);

        size_t totalEntries() const;

    private:
        struct Publication;
        struct Publisher;

        Publication* findPublication(const std::string& id) const;
        Publisher* findPublisher(const std::string& id) const;
        std::string uniqueFolderName(const std::string& wanted, const std::set<std::string>& takenKeys) const;
        std::set<std::string> publisherFolderKeys() const;
        std::set<std::string> publicationFolderKeys(const Publisher& publisher) const;
        ItemInfo publisherItem(const Publisher& publisher) const;
        ItemInfo publicationItem(const Publication& publication) const;
        ItemInfo entryItem(const Publication& publication, int64_t index) const;
        bool inWorkingSet(const Publication& publication, int64_t index) const;
        void record(const std::string& id, bool deleted);
        void removePublication(const std::string& id);
        std::string versioned(const std::string& id) const;
        void forgetRevisions(const std::string& prefix);
        static std::string validate(const std::vector<Entry>& entries, const FoldFunction& fold,
                                    std::vector<int64_t>* parents);
        static void index(Publication* publication);

        std::string m_InstanceId;
        FoldFunction m_Fold;
        std::map<std::string, std::unique_ptr<Publisher>> m_Publishers;
        std::map<std::string, std::unique_ptr<Publication>> m_Publications;
        uint64_t m_NextPublicationSeq = 1;
        std::map<std::string, uint32_t> m_Revisions; // item id -> times it was restored
        struct PendingRestore
        {
            bool reported = false; // the first report went out; the follow-up is next
            int64_t dueAt = 0;     // 0 until armed
        };
        std::map<std::string, PendingRestore> m_PendingRestores;

        struct Change
        {
            uint64_t seq;
            std::string id;
            bool deleted;
        };
        std::deque<Change> m_Changes;
        uint64_t m_LastSeq = 0;
    };
}
}
