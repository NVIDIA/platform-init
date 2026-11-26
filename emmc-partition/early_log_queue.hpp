// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 NVIDIA
#pragma once

#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace emmc::early_log
{

// Outcome of replaying a batch of queued records.
enum class ReplayResult
{
    // Every record was accepted by the logger.
    Logged,
    // The logger rejected a record. It and every later record were appended
    // to the requeue file, so a later flush can retry them.
    Requeued,
    // The logger rejected a record and the requeue file could not be written.
    // The caller must keep the source file so the records are not lost.
    RequeueFailed,
};

using LogRecordFn =
    std::function<bool(const std::string& level, const std::string& message)>;

// Splits text into lines without their newline characters.
std::vector<std::string> splitLines(const std::string& text);

// Parses one queued record, "<level>\t<message>". Tabs at either end of the
// line are ignored. The level is empty when the line holds no record.
std::pair<std::string, std::string> parseRecord(std::string_view line);

// Appends data to path, creating the file if needed. Returns false when the
// open, any write (including a short write), or the close fails.
bool appendToFile(const std::string& path, const std::string& data);

// Replays the records in text through logRecord, in order. Lines that hold no
// record are skipped. The first record logRecord rejects, and every record
// after it, is appended to requeuePath without being logged again.
ReplayResult replayRecords(const std::string& text,
                           const LogRecordFn& logRecord,
                           const std::string& requeuePath);

} // namespace emmc::early_log
