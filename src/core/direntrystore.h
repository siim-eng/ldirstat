#pragma once

#include <array>
#include <cassert>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <span>
#include <utility>
#include <vector>

#include "direntry.h"

namespace ldirstat {

// Each worker appends to its own page of 32,768 entries. Entry addresses stay stable as pages are added.
// Use at() while workers can allocate pages. Use operator[] after they finish.
class DirEntryStore {
public:
    static constexpr uint32_t kEntriesPerPage = 1u << EntryRef::kIndexBits;
    static constexpr uint32_t kMaxPages = EntryRef::kMaxPageId + 1;

private:
    static constexpr size_t kPageAlignment = 64;

    struct alignas(kPageAlignment) Page {
        std::array<DirEntry, kEntriesPerPage> entries{};
        uint32_t used = 0;
    };

public:
    using PageHandle = Page;

    // maxPages caps the store below kMaxPages (tests use it to exercise the out-of-pages path).
    explicit DirEntryStore(uint32_t maxPages = kMaxPages)
        : maxPages_(maxPages < kMaxPages ? maxPages : kMaxPages) {}

    struct AppendCursor {
        uint32_t pageId = UINT32_MAX;
        PageHandle *page = nullptr;

        bool valid() const { return page != nullptr; }
    };

    void clear() {
        std::unique_lock lock(mutex_);
        pages_.clear();
    }

    // Exchange the contents. References to the stores stay valid, and each EntryRef belongs to the other store.
    // No other thread may use either store.
    void swap(DirEntryStore &other) noexcept {
        pages_.swap(other.pages_);
        std::swap(maxPages_, other.maxPages_);
    }

    // Thread-safe. Allocates a new empty page and returns an append cursor
    // that can be used without page lookup on the hot path. Returns an
    // invalid cursor at the page cap or when the allocation fails (ENOMEM).
    AppendCursor allocateAppendCursor() {
        {
            std::shared_lock lock(mutex_);
            if (pages_.size() >= maxPages_) return {};
        }
        try {
            auto page = std::make_unique<Page>();
            std::unique_lock lock(mutex_);
            // Re-check: other workers may have taken the last pages while this one allocated.
            // cppcheck-suppress knownConditionTrueFalse
            if (pages_.size() >= maxPages_) return {};
            auto id = static_cast<uint32_t>(pages_.size());
            pages_.push_back(std::move(page));
            return {id, pages_.back().get()};
        } catch (const std::bad_alloc &) {
            return {};
        }
    }

    // Before starting workers, take up to maxCount pages with more than 5% free space.
    std::vector<AppendCursor> reusableAppendCursors(size_t maxCount) {
        std::vector<AppendCursor> cursors;
        cursors.reserve(maxCount);
        for (uint32_t i = 0; i < pages_.size(); ++i) {
            Page *page = pages_[i].get();
            if (page->used >= kEntriesPerPage) continue;
            const uint32_t freeEntries = kEntriesPerPage - page->used;
            if (static_cast<uint64_t>(freeEntries) * 100 <= static_cast<uint64_t>(kEntriesPerPage) * 5) continue;
            cursors.push_back({i, page});
            if (cursors.size() >= maxCount) break;
        }
        return cursors;
    }

    // NOT thread-safe per page. Caller must have exclusive access to cursor.page.
    // Returns an EntryRef to the claimed entry. If the page is full, allocates
    // a new page and updates the cursor. Returns kNoEntry when no page can be allocated.
    EntryRef add(AppendCursor &cursor) {
        if (!cursor.valid() || cursor.page->used >= kEntriesPerPage) {
            cursor = allocateAppendCursor();
            if (!cursor.valid()) return kNoEntry;
        }

        const EntryRef ref = EntryRef::make(cursor.pageId, cursor.page->used);
        ++cursor.page->used;
        return ref;
    }

    // Unlocked lookup — use only when the store is not growing (post-scan).
    DirEntry &operator[](EntryRef ref) { return pageFor(ref.pageId())->entries[ref.index()]; }
    const DirEntry &operator[](EntryRef ref) const { return pageFor(ref.pageId())->entries[ref.index()]; }

    // Thread-safe lookup — safe to call while other threads may allocate pages.
    DirEntry &at(EntryRef ref) { return safePageFor(ref.pageId())->entries[ref.index()]; }
    const DirEntry &at(EntryRef ref) const { return safePageFor(ref.pageId())->entries[ref.index()]; }

    // Detach the subtree, subtract its totals from each ancestor and restore sibling order.
    // The arena retains the detached entries until clear().
    void remove(EntryRef ref) {
        DirEntry &entry = (*this)[ref];
        EntryRef parentRef = entry.parent;
        if (!parentRef.valid()) return;

        unlinkChild((*this)[parentRef], ref);

        if (entry.hasIncompleteTotal()) refreshIncompleteAncestors(parentRef);

        // Propagate size and count changes up to root.
        const uint64_t removedAllocated = entry.allocatedSize;
        const uint64_t removedApparent = apparentContribution(entry);
        const uint32_t removedFiles = entry.isDir() ? entry.fileCount : (entry.isFile() ? 1 : 0);
        const uint32_t removedDirs = entry.isDir() ? (entry.dirCount + 1) : 0;

        for (EntryRef ancestor = parentRef; ancestor.valid(); ancestor = (*this)[ancestor].parent) {
            DirEntry &a = (*this)[ancestor];
            a.allocatedSize -= removedAllocated;
            a.apparentSize -= removedApparent;
            a.fileCount -= removedFiles;
            a.dirCount -= removedDirs;
        }
        if (removedAllocated != 0) {
            for (EntryRef ancestor = parentRef; ancestor.valid(); ancestor = (*this)[ancestor].parent)
                repositionShrunk(ancestor);
        }

        // Clear the removed entry's links.
        entry.parent = kNoEntry;
        entry.nextSibling = kNoEntry;
    }

    // Exclusive post-scan update on a propagated, size-sorted tree. Detach regular files
    // and symlinks once each. Ignore kNoEntry, detached entries and other types.
    // All valid refs must belong to this store.
    void removeFiles(std::span<const EntryRef> refs);

    struct HardLinks {
        EntryRef ref;
        uint32_t count = 0;
        uint64_t allocatedBytes = 0; // the whole file, not a share
    };
    // Exclusive post-scan update after other links to these files were removed. Recalculates each file's
    // share, the ancestor totals and the sibling order. Ignores detached files and unchanged counts.
    void updateHardLinks(std::span<const HardLinks> files);

    uint32_t pageCount() const {
        std::shared_lock lock(mutex_);
        return static_cast<uint32_t>(pages_.size());
    }

private:
    void refreshIncompleteAncestors(EntryRef ref) {
        while (ref.valid()) {
            DirEntry &dir = (*this)[ref];
            for (EntryRef child = dir.firstChild; child.valid(); child = (*this)[child].nextSibling) {
                if ((*this)[child].hasIncompleteTotal()) return;
            }
            dir.flags &= static_cast<uint8_t>(~DirEntry::kIncompleteSubtreeFlag);
            // This directory's own problem keeps every ancestor incomplete.
            if (dir.hasDirectProblem()) return;
            ref = dir.parent;
        }
    }

    void unlinkChild(DirEntry &parent, EntryRef ref) {
        const EntryRef next = (*this)[ref].nextSibling;
        if (parent.firstChild == ref) {
            parent.firstChild = next;
        } else {
            for (EntryRef prev = parent.firstChild; prev.valid(); prev = (*this)[prev].nextSibling) {
                DirEntry &prevEntry = (*this)[prev];
                if (prevEntry.nextSibling == ref) {
                    prevEntry.nextSibling = next;
                    break;
                }
            }
        }
        parent.childCount--;
    }

    // Move the smaller entry past larger siblings, stopping before the first tie.
    void repositionShrunk(EntryRef ref) {
        DirEntry &entry = (*this)[ref];
        if (!entry.parent.valid()) return;
        const EntryRef next = entry.nextSibling;
        if (!next.valid() || (*this)[next].allocatedSize <= entry.allocatedSize) return;

        DirEntry &parent = (*this)[entry.parent];
        unlinkChild(parent, ref);
        parent.childCount++;

        EntryRef after = next;
        for (EntryRef candidate = (*this)[after].nextSibling;
             candidate.valid() && (*this)[candidate].allocatedSize > entry.allocatedSize;
             candidate = (*this)[candidate].nextSibling)
            after = candidate;
        entry.nextSibling = (*this)[after].nextSibling;
        (*this)[after].nextSibling = ref;
    }

    Page *pageFor(uint32_t pageId) { return pages_[pageId].get(); }
    const Page *pageFor(uint32_t pageId) const { return pages_[pageId].get(); }

    Page *safePageFor(uint32_t pageId) {
        std::shared_lock lock(mutex_);
        return pages_[pageId].get();
    }
    const Page *safePageFor(uint32_t pageId) const {
        std::shared_lock lock(mutex_);
        return pages_[pageId].get();
    }

    std::vector<std::unique_ptr<Page>> pages_;
    mutable std::shared_mutex mutex_;
    uint32_t maxPages_;
};

} // namespace ldirstat
