#pragma once

#include "savedscan/savedscan.h"

#include <QString>

#include <cstdint>
#include <utility>

namespace ldirstat {

// Describes the scan that the main window shows.
struct ScanInfo {
    enum class Origin : uint8_t {
        None,
        Live,  // scanned from the filesystem
        Saved, // loaded from a file
    };

    Origin origin = Origin::None;
    QString sourceFile; // for Origin::Saved
    // Times, the "modified after scan" flag, and for Origin::Saved the program that wrote the file.
    SavedScanInfo details;
    // Grows with every new scan, so that a delayed callback can tell that its entries are gone.
    uint64_t documentGeneration = 0;

    // Only a live scan matches files that LDirStat may open or change.
    bool readOnly() const { return origin != Origin::Live; }

    // LDirStat records the creation time of a file if it is later than the modification time. Other programs do not.
    bool hasCreationTimes() const { return origin != Origin::Saved || details.program == "ldirstat"; }

    // Describe another scan. Use this instead of an assignment, which would reset the generation.
    void replace(Origin newOrigin, SavedScanInfo newDetails = {}, QString newSourceFile = {}) {
        origin = newOrigin;
        details = std::move(newDetails);
        sourceFile = std::move(newSourceFile);
        ++documentGeneration;
    }
};

} // namespace ldirstat
