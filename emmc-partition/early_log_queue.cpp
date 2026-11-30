// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: 2026 NVIDIA

#include "early_log_queue.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <sstream>

namespace emmc::early_log
{

std::vector<std::string> splitLines(const std::string& text)
{
    std::vector<std::string> lines;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);)
    {
        lines.push_back(line);
    }
    return lines;
}

std::pair<std::string, std::string> parseRecord(std::string_view line)
{
    auto trim = [](std::string_view s) {
        while (!s.empty() && s.front() == '\t')
        {
            s.remove_prefix(1);
        }
        while (!s.empty() && s.back() == '\t')
        {
            s.remove_suffix(1);
        }
        return s;
    };
    line = trim(line);
    auto tab = line.find('\t');
    if (tab == std::string_view::npos)
    {
        return {std::string(line), {}};
    }
    return {std::string(line.substr(0, tab)),
            std::string(trim(line.substr(tab + 1)))};
}

bool appendToFile(const std::string& path, const std::string& data)
{
    int fd =
        open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0)
    {
        return false;
    }
    size_t done = 0;
    while (done < data.size())
    {
        ssize_t n = write(fd, data.data() + done, data.size() - done);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            close(fd);
            return false;
        }
        done += static_cast<size_t>(n);
    }
    return close(fd) == 0;
}

ReplayResult replayRecords(const std::string& text,
                           const LogRecordFn& logRecord,
                           const std::string& requeuePath)
{
    std::string kept;
    bool rejected = false;
    for (const auto& line : splitLines(text))
    {
        auto [level, message] = parseRecord(line);
        if (level.empty())
        {
            continue;
        }
        if (rejected || !logRecord(level, message))
        {
            rejected = true;
            kept += level + '\t' + message + '\n';
        }
    }
    if (!rejected)
    {
        return ReplayResult::Logged;
    }
    return appendToFile(requeuePath, kept) ? ReplayResult::Requeued
                                           : ReplayResult::RequeueFailed;
}

} // namespace emmc::early_log
