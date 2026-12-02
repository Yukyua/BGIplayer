#include "bgiplayer/vm.hpp"
#include <bit>
#include <cstring>

namespace bgiplayer {
namespace {
uint32_t resource_key_address(std::string_view key) {
    uint64_t value = 0;
    const auto separator = key.find(':');
    if (separator == std::string_view::npos || separator == 0)
        throw BpFault("loaded resource has an invalid address key");
    for (const char digit : key.substr(0, separator)) {
        if (digit < '0' || digit > '9')
            throw BpFault("loaded resource has an invalid address key");
        value = value * 10U + static_cast<unsigned>(digit - '0');
        if (value > UINT32_MAX)
            throw BpFault("loaded resource address exceeds VM width");
    }
    return static_cast<uint32_t>(value);
}
}

bool VM::resource_record_is_referenced(uint32_t id) const {
    const auto references = [id](const Thread& thread, bool active, uint32_t base) {
        if (active && base == id) return true;
        return std::any_of(thread.frame_stack.begin(), thread.frame_stack.end(),
            [id](const CallFrame& frame) {
                return frame.has_code_resource && frame.code_resource_base == id;
            });
    };
    if (references(root_container_thread_, false, 0)) return true;
    if (references(thread_, has_active_code_resource_, active_code_resource_base_))
        return true;
    // The saved main program's active segment is held by the scheduler's
    // local selection state. Defer retirement during this pass; the scheduler
    // collects immediately after restoring that selection and its fallbacks.
    if (scheduler_saved_thread_) return true;
    for (const auto& [handle, state] : program_threads_)
        if (references(state.thread, state.has_code_resource, state.code_resource_base))
            return true;
    const auto segment = resource_segments_.find(id);
    if (segment == resource_segments_.end()) return false;
    const uint32_t length = segment->second.code_size;
    const auto points_here = [id,length](uint32_t value) {
        if ((value >> 26U) == 1U) value &= 0x03FFFFFFU;
        else if (value >= Memory::kCodeTag) return false;
        return value >= id && value - id < length;
    };
    const auto thread_values = [&](const Thread& thread) {
        for (uint32_t value : thread.stack.values()) if (points_here(value)) return true;
        for (uint32_t value : thread.command_queue) if (points_here(value)) return true;
        for (const auto& triple : thread.triple_command_queue)
            for (uint32_t value : triple) if (points_here(value)) return true;
        return false;
    };
    if (thread_values(thread_) || thread_values(root_container_thread_)) return true;
    for (const auto& [handle,state] : program_threads_)
        if (thread_values(state.thread)) return true;
    const auto bytes_reference = [&](std::span<const uint8_t> bytes) {
        // VM pointers may be unaligned; memcpy is a safe unaligned load.
        for (std::size_t at = 0; at + 4U <= bytes.size(); ++at) {
            uint32_t value;
            if constexpr (std::endian::native == std::endian::little)
                std::memcpy(&value, bytes.data() + at, 4);
            else value = uint32_t(bytes[at]) | (uint32_t(bytes[at+1]) << 8U) |
                         (uint32_t(bytes[at+2]) << 16U) | (uint32_t(bytes[at+3]) << 24U);
            if (points_here(value)) return true;
        }
        return false;
    };
    if (bytes_reference(std::span<const uint8_t>(memory_.frame_).first(
            std::min(memory_.global_frame_written_size_,memory_.frame_.size())))) return true;
    const auto live_frame = [&](const std::vector<uint8_t>& frame, const Thread& thread) {
        const std::size_t first = std::min<std::size_t>(thread.data_base,frame.size());
        const std::size_t last = std::min<std::size_t>(thread.base,frame.size());
        return last > first && bytes_reference(std::span<const uint8_t>(frame).subspan(first,last-first));
    };
    if (live_frame(memory_.local_frame_,thread_)) return true;
    for (const auto& [handle,state] : program_threads_) {
        const auto* backing = &state.frame;
        uint32_t owner = state.allocation_owner_id;
        for (std::size_t depth=0; owner != 0 && depth <= program_threads_.size(); ++depth) {
            if (owner == thread_.id) { backing=&memory_.local_frame_; break; }
            const auto found=program_threads_.find(owner);
            if (found==program_threads_.end()) break;
            backing=&found->second.frame; owner=found->second.allocation_owner_id;
        }
        if (live_frame(*backing,state.thread)) return true;
    }
    for (const auto& [handle,bytes] : memory_.heap_allocations_)
        if (bytes_reference(bytes)) return true;
    return false;
}

void VM::retire_resource_record(uint32_t id) {
    resource_retirement_pending_ = true;
    // Original program arenas retain their bytes after an unload. A worker
    // or a physical return frame may still address that span. Pin its host
    // translation until that reference has gone, then collect on allocation.
    if (resource_record_is_referenced(id)) return;
    resource_segments_.erase(id);
    const std::string prefix = std::to_string(id) + ':';
    for (auto it = resource_cache_.begin(); it != resource_cache_.end();) {
        if (it->first.starts_with(prefix)) it = resource_cache_.erase(it);
        else ++it;
    }
}

void VM::release_thread_resources(uint32_t id) {
    // Destroying a borrower can drop the final active/stack reference even
    // when that thread never owned a loaded program record itself.
    resource_retirement_pending_ = true;
    const auto owner = resource_orders_by_thread_.find(id);
    if (owner == resource_orders_by_thread_.end()) return;
    const auto records = std::move(owner->second);
    resource_orders_by_thread_.erase(owner);
    for (const uint32_t record : records) retire_resource_record(record);
}

void VM::collect_retired_resource_records() {
    // Selection changes alone do not trigger a root scan every frame.
    if (scheduler_saved_thread_) { resource_retirement_pending_=true; return; }
    std::set<uint32_t> owned;
    for (const auto& [thread, records] : resource_orders_by_thread_)
        owned.insert(records.begin(), records.end());
    struct Candidate {
        uint32_t id;
        uint32_t length;
        bool referenced = false;
    };
    std::vector<Candidate> candidates;
    std::vector<uint32_t> no_segment;
    for (const auto& [key, data] : resource_cache_) {
        (void)data;
        const uint32_t id = resource_key_address(key);
        if (owned.contains(id)) continue;
        const auto seg = resource_segments_.find(id);
        if (seg == resource_segments_.end()) {
            no_segment.push_back(id);
        } else {
            candidates.push_back({id, seg->second.code_size, false});
        }
    }
    const auto erase_record = [&](uint32_t id) {
        resource_segments_.erase(id);
        const std::string prefix = std::to_string(id) + ':';
        for (auto it = resource_cache_.begin(); it != resource_cache_.end();) {
            if (it->first.starts_with(prefix)) it = resource_cache_.erase(it);
            else ++it;
        }
    };
    for (uint32_t id : no_segment) {
        if (!resource_record_is_referenced(id)) erase_record(id);
    }
    if (candidates.empty()) {
        resource_retirement_pending_ = false;
        return;
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate& a, const Candidate& b) { return a.id < b.id; });
    size_t unreferenced = candidates.size();
    const auto mark_id = [&](uint32_t id) {
        for (auto& c : candidates) {
            if (!c.referenced && c.id == id) {
                c.referenced = true;
                --unreferenced;
            }
        }
    };
    const auto scan_thread_frames = [&](const Thread& thread, bool active, uint32_t base) {
        if (active) mark_id(base);
        for (const CallFrame& frame : thread.frame_stack) {
            if (frame.has_code_resource) mark_id(frame.code_resource_base);
        }
    };
    scan_thread_frames(root_container_thread_, false, 0);
    scan_thread_frames(thread_, has_active_code_resource_, active_code_resource_base_);
    for (const auto& [handle, state] : program_threads_) {
        (void)handle;
        scan_thread_frames(state.thread, state.has_code_resource, state.code_resource_base);
    }
    uint32_t min_addr = UINT32_MAX;
    uint32_t max_addr = 0;
    const auto recompute_bounds = [&]() {
        min_addr = UINT32_MAX;
        max_addr = 0;
        for (const auto& c : candidates) {
            if (c.referenced || c.length == 0) continue;
            if (c.id < min_addr) min_addr = c.id;
            const uint64_t end = uint64_t(c.id) + c.length;
            const uint32_t clamped = end > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(end);
            if (clamped > max_addr) max_addr = clamped;
        }
    };
    recompute_bounds();
    const auto check_value = [&](uint32_t value) {
        if ((value >> 26U) == 1U) value &= 0x03FFFFFFU;
        else if (value >= Memory::kCodeTag) return;
        if (value < min_addr || value >= max_addr) return;
        for (auto& c : candidates) {
            if (!c.referenced && value >= c.id && value - c.id < c.length) {
                c.referenced = true;
                --unreferenced;
                if (unreferenced == 0) return;
            }
        }
    };
    const auto scan_thread_values = [&](const Thread& thread) {
        for (uint32_t value : thread.stack.values()) {
            check_value(value);
            if (unreferenced == 0) return;
        }
        for (uint32_t value : thread.command_queue) {
            check_value(value);
            if (unreferenced == 0) return;
        }
        for (const auto& triple : thread.triple_command_queue) {
            for (uint32_t value : triple) {
                check_value(value);
                if (unreferenced == 0) return;
            }
        }
    };
    if (unreferenced > 0 && min_addr < max_addr) {
        scan_thread_values(thread_);
        if (unreferenced > 0) scan_thread_values(root_container_thread_);
        for (const auto& [handle, state] : program_threads_) {
            (void)handle;
            if (unreferenced == 0) break;
            scan_thread_values(state.thread);
        }
    }
    const auto scan_bytes = [&](std::span<const uint8_t> bytes) {
        if (unreferenced == 0 || min_addr >= max_addr || bytes.size() < 4U) return;
        const uint8_t* const data = bytes.data();
        const std::size_t size = bytes.size();
        for (std::size_t at = 0; at + 4U <= size;) {
            if (min_addr > 0U && at + 8U <= size) {
                uint64_t word;
                std::memcpy(&word, data + at, 8);
                if (word == 0U) {
                    at += 5U;
                    continue;
                }
            }
            uint32_t value;
            if constexpr (std::endian::native == std::endian::little)
                std::memcpy(&value, data + at, 4);
            else value = uint32_t(data[at]) | (uint32_t(data[at+1]) << 8U) |
                         (uint32_t(data[at+2]) << 16U) | (uint32_t(data[at+3]) << 24U);
            check_value(value);
            if (unreferenced == 0) return;
            ++at;
        }
    };
    if (unreferenced > 0 && min_addr < max_addr) {
        recompute_bounds();
        scan_bytes(std::span<const uint8_t>(memory_.frame_).first(
            std::min(memory_.global_frame_written_size_, memory_.frame_.size())));
    }
    const auto scan_live_frame = [&](const std::vector<uint8_t>& frame, const Thread& thread) {
        if (unreferenced == 0 || min_addr >= max_addr) return;
        const std::size_t first = std::min<std::size_t>(thread.data_base, frame.size());
        const std::size_t last = std::min<std::size_t>(thread.base, frame.size());
        if (last > first) scan_bytes(std::span<const uint8_t>(frame).subspan(first, last - first));
    };
    if (unreferenced > 0 && min_addr < max_addr) {
        scan_live_frame(memory_.local_frame_, thread_);
        for (const auto& [handle, state] : program_threads_) {
            (void)handle;
            if (unreferenced == 0) break;
            const auto* backing = &state.frame;
            uint32_t owner = state.allocation_owner_id;
            for (std::size_t depth = 0; owner != 0 && depth <= program_threads_.size(); ++depth) {
                if (owner == thread_.id) { backing = &memory_.local_frame_; break; }
                const auto found = program_threads_.find(owner);
                if (found == program_threads_.end()) break;
                backing = &found->second.frame;
                owner = found->second.allocation_owner_id;
            }
            scan_live_frame(*backing, state.thread);
        }
        for (const auto& [handle, bytes] : memory_.heap_allocations_) {
            (void)handle;
            if (unreferenced == 0) break;
            scan_bytes(bytes);
        }
    }
    for (const auto& c : candidates) {
        if (!c.referenced) erase_record(c.id);
    }
    resource_retirement_pending_ = false;
}

uint32_t VM::allocate_resource_address(std::size_t bytes) {
    // PE64 140088CE0 appends to each thread's +64 cursor; 140088C80
    // subtracts the retired record's length. These addresses are host-side
    // translations of those independent arenas. A process-wide monotonic
    // counter eventually collided with the translated code/data tag bits.
    collect_retired_resource_records();

    // Root code can grow when FF executes a mediated module. Reserve its
    // declared arena capacity, not just today's loaded bytes: otherwise an
    // older translated resource can alias newly appended root literals.
    // Original main-program capacity is 8 MiB (00498250); this is a host
    // address reservation only, not an eagerly allocated pixel/code buffer.
    uint64_t cursor = std::max<std::size_t>({1, memory_.code().size(),
        main_code_.size(), thread_.code_capacity});
    for (const auto& [id, state] : program_threads_) {
        cursor = std::max<uint64_t>(cursor, state.code.size());
        cursor = std::max<uint64_t>(cursor, state.thread.code_capacity);
    }
    for (const auto& frame : module_frames_)
        cursor = std::max<uint64_t>(cursor, frame.root_code_before.size());
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    for (const auto& [key, data] : resource_cache_) {
        const uint32_t id = resource_key_address(key);
        const auto segment = resource_segments_.find(id);
        const uint64_t size = segment == resource_segments_.end()
            ? data.size() : segment->second.code_size;
        ranges.emplace_back(id, static_cast<uint64_t>(id) + std::max<uint64_t>(1, size));
    }
    // Normal loads have matching cache/segment records. Reserve a segment
    // even if a restored or diagnostic state omitted its cache entry.
    for (const auto& [id, segment] : resource_segments_)
        ranges.emplace_back(id, static_cast<uint64_t>(id) +
            std::max<uint64_t>(1, segment.code_size));
    std::sort(ranges.begin(), ranges.end());
    const uint64_t length = std::max<std::size_t>(1, bytes);
    for (const auto& [begin, end] : ranges) {
        if (end <= cursor) continue;
        if (begin >= cursor && begin - cursor >= length) break;
        cursor = std::max(cursor, end);
    }
    if (cursor >= Memory::kCodeTag || length > Memory::kCodeTag - cursor)
        throw BpFault("loaded program host address space exhausted");
    next_resource_offset_ = static_cast<uint32_t>(cursor + length);
    return static_cast<uint32_t>(cursor);
}
} // namespace bgiplayer
