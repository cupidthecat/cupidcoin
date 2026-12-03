// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once

namespace cupid::history_archive_testing {
enum class Event { archive_written, restore_block_committed, before_publish, after_publish,
                   restore_replay_finished };
// Test-only object; not linked into normal binaries.
void set_event_hook(void (*hook)(Event));
}
