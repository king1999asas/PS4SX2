// SPDX-License-Identifier: GPL-3.0+
// (AI-assisted) Bounded background sink for the standalone PS4 VM log.
#pragma once

#include <cstddef>

namespace PS4ProbeLogger
{
	// Call before producers start. The caller retains ownership of fd.
	int Start(int fd, bool synchronous, bool kernel_mirror);
	void Write(const char* text, std::size_t length);
	// (AI-assisted) Once the file would pass `limit` bytes, cut it back to its first `keep_head` bytes and
	// a marker, and carry on: the start (settings, boot) and the latest lines survive. 0 = no limit.
	void SetSizeLimit(std::size_t limit, std::size_t keep_head);
	void LogStatus();
	// Call after producers stop; drains the queue before detaching fd.
	void Stop();
} // namespace PS4ProbeLogger
