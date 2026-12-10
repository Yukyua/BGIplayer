#include "bgiplayer/vm.hpp"
#include <iostream>

namespace bgiplayer {

uint32_t VM::icon_input_window_key(const IconInputProcessor& processor) const {
    // PE32 004201E0 / PE64 140056810; use the live window virtual key.
    return base_display_priority(processor.window);
}

void VM::register_icon_processor_input(IconInputProcessor& processor) {
    const auto& words = processor.basic_layout
        ? processor.basic_layout->words : std::array<uint32_t, 8>{};
    const bool configured = processor.basic_layout || !processor.layout.groups.empty();
    if (!configured) return;
    const uint32_t modal = processor.mode == 0 ? words[3] : processor.layout.words[3];
    const uint32_t parent_region = processor.mode == 0 ? words[4] : processor.layout.words[4];
    const bool trace = debug_trace(DebugTrace::IconInput);
    if (trace) std::cout << "ICON_INPUT_LAYOUT processor=" << processor.id
        << " mode=" << processor.mode << " window_key=" << icon_input_window_key(processor)
        << " modal=" << modal << " parent_region=" << parent_region
        << " auto_select=" << (processor.mode == 0 ? words[7] : processor.layout.words[7]) << '\n';
    if (modal != 0) {
        const auto key = icon_input_window_key(processor);
        arm_input_capture(key);
        icon_input_capture_owners_[processor.id] = key;
    }
    else if (parent_region != 0) add_display_object_region(processor.window);
}

void VM::release_icon_processor_input(const IconInputProcessor& processor) {
    const bool configured = processor.basic_layout || !processor.layout.groups.empty();
    if (!configured) return;
    const uint32_t modal = processor.mode == 0
        ? processor.basic_layout->words[3] : processor.layout.words[3];
    const uint32_t parent_region = processor.mode == 0
        ? processor.basic_layout->words[4] : processor.layout.words[4];
    if (modal != 0) {
        disarm_input_capture(icon_input_window_key(processor));
        icon_input_capture_owners_.erase(processor.id);
    }
    else if (parent_region != 0) remove_input_region(processor.window);
}

bool VM::icon_input_priority_hit(const IconInputProcessor& processor, int32_t x, int32_t y) const {
    // 004511A0 / 14008F2C0: capture gate first, then the child's global region.
    const auto key = icon_input_window_key(processor);
    // This is the owner-capture gate (00479DC0 / 1400C6330), not the
    // keyboard gate 00478E90, which also consults Sys0:10's global flag.
    for (const auto& [owner, priority] : icon_input_capture_owners_)
        if (priority > key) return false;
    return input_region_hit_at(key + 0x8000U, x, y);
}

bool VM::input_object_mask_hit(uint32_t object, int32_t x, int32_t y,
                                uint32_t width, uint32_t height) const {
    if (x < 0 || y < 0 || static_cast<uint32_t>(x) >= width ||
        static_cast<uint32_t>(y) >= height) return false;
    // Extended virtual children transform the point into their bitmap space
    // before applying the independent word12 mask, then test the parent.
    for (const auto& [id, processor] : icon_input_processors_) {
        (void)id;
        for (const auto& group : processor.layout.groups)
            for (std::size_t index = 0; index < group.icons.size(); ++index) {
                const auto& icon = group.icons[index];
                if (icon.display_object_id != object) continue;
                const auto bounds = icon_render_bounds(group, index);
                const double dx = x + bounds.left - icon.render_x;
                const double dy = y + bounds.top - icon.render_y;
                const double angle = icon_render_angle_degrees(icon) * std::numbers::pi / 180.0;
                const auto bitmap = graphics_surfaces_.find(icon_render_bitmap(group,index));
                if (bitmap == graphics_surfaces_.end()) return false;
                const auto pixel = icon_source_pixel(dx*std::cos(angle)+dy*std::sin(angle),
                    -dx*std::sin(angle)+dy*std::cos(angle), bitmap->second.width,bitmap->second.height);
                if (!pixel) return false;
                const auto mask = object_masks_.find(object);
                if (mask != object_masks_.end()) {
                    const auto& m=mask->second;
                    const auto offset=static_cast<std::size_t>(pixel->second)*m.stride+(pixel->first>>3U);
                    if(pixel->first>=m.width || pixel->second>=m.height || offset>=m.bits.size() ||
                       (m.bits[offset]&(1U<<(pixel->first&7U)))==0) return false;
                }
                const auto parent=display_object_states_.find(processor.window);
                return parent != display_object_states_.end() && input_object_mask_hit(processor.window,
                    x+bounds.left,y+bounds.top,parent->second.width,parent->second.height);
            }
    }
    // 00420F80 / 140055890. A missing mask is an enabled rectangular hit,
    // not the current frame's opacity. Explicit masks are cached one-bit maps.
    const auto mask = object_masks_.find(object);
    if (mask != object_masks_.end()) {
        const auto& state = mask->second;
        if (static_cast<uint32_t>(x) >= state.width || static_cast<uint32_t>(y) >= state.height)
            return false;
        const auto offset = static_cast<std::size_t>(y) * state.stride +
                            (static_cast<uint32_t>(x) >> 3U);
        if (offset >= state.bits.size() ||
            (state.bits[offset] & (1U << (static_cast<uint32_t>(x) & 7U))) == 0) return false;
    }
    if (window_objects_.count(object) != 0) return true;
    // Child virtual 0042FCD0 / 140067160 also checks its parent's mask.
    for (const auto& [id, processor] : icon_input_processors_) {
        const auto display = display_object_states_.find(processor.window);
        if (display == display_object_states_.end()) continue;
        const auto child = display_object_states_.find(object);
        if (child == display_object_states_.end()) continue;
        const auto parent_hit = [&] {
            return input_object_mask_hit(processor.window,
                x + child->second.x - display->second.x,
                y + child->second.y - display->second.y,
                display->second.width, display->second.height);
        };
        for (const auto& group : processor.layout.groups)
            for (const auto& icon : group.icons)
                if (icon.display_object_id == object) return parent_hit();
        if (processor.basic_layout)
            for (const auto& group : processor.basic_layout->groups)
                for (const auto& icon : group.icons)
                    if (icon.display_object_id == object) return parent_hit();
    }
    return true;
}

bool VM::queue_icon_input_at(int32_t x, int32_t y, bool pressed) {
    bool generated = false;
    // Refresh every processor before deciding which window owns the input.
    // Otherwise map iteration can test a lower window against stale regions.
    for (const auto& [id, processor] : icon_input_processors_) {
        refresh_icon_input_regions(id);
        refresh_basic_icon_input_regions(id);
    }
    update_extended_icon_hover_at(x, y);
    update_basic_icon_hover_at(x, y);
    bool consumed_pointer_press = false;
    for (auto& [id, processor] : icon_input_processors_) {
        if (pressed && !consumed_pointer_press) {
            const bool configured = processor.mode == 0
                ? bool(processor.basic_layout)
                : !processor.layout.groups.empty();
            const bool active = processor.mode != 0 || processor.state[0] != 0;
            if (configured && active) {
                const uint32_t key = icon_input_window_key(processor);
                bool blocked_by_capture = false;
                for (const auto& [owner, priority] : icon_input_capture_owners_) {
                    (void)owner;
                    if (priority > key) {
                        blocked_by_capture = true;
                        break;
                    }
                }
                if (!blocked_by_capture) {
                    const uint32_t modal = processor.mode == 0
                        ? processor.basic_layout->words[3] : processor.layout.words[3];
                    const uint32_t parent_region = processor.mode == 0
                        ? processor.basic_layout->words[4] : processor.layout.words[4];
                    // Original 004500D0 polls 004796D0 for the child key
                    // (window_key + 0x8000) and, when modal or parent_region
                    // is set, for window_key. A matching region consumes
                    // descriptor 1 via 00479300 so lower text capture cannot
                    // later observe a stale press after the cursor leaves.
                    if (input_region_hit_at(key + 0x8000U, x, y) ||
                        ((modal != 0U || parent_region != 0U) &&
                         input_region_hit_at(key, x, y))) {
                        (void)input_descriptor_result(1);
                        consumed_pointer_press = true;
                    }
                }
            }
        }
        if (pressed && (generated || !icon_input_priority_hit(processor, x, y))) continue;
        if (pressed && processor.mode == 0 && processor.state[0] == 0) {
            continue;
        }
        const auto window =
            window_objects_.find(processor.window);
        const int32_t window_x =
            window == window_objects_.end()
                ? 0
                : window->second.x;
        const int32_t window_y =
            window == window_objects_.end()
                ? 0
                : window->second.y;
        if (!pressed) {
            if (processor.mode != 0 && processor.pending_icon) {
                const auto pending = *processor.pending_icon;
                processor.pending_icon.reset();
                if (extended_icon_input_hit_at(processor, x, y) == pending) {
                    accept_extended_icon_input(processor, pending, x, y);
                    generated = true;
                }
            }
            if (processor.pressed_icon) {
                processor.pressed_icon.reset();
                if (processor.mode != 0) mark_window_composite_dirty(processor.window);
                generated = true;
            }
            // Mouse-up is not a 10000006(state=0) action. The original only
            // emits that notification for a separately matched shortcut.
            continue;
        }
        processor.pending_icon.reset();
        const auto hit = extended_icon_input_hit_at(processor,x,y);
        const std::optional<std::size_t> best_group = hit
            ? std::optional<std::size_t>(*hit >> 16U) : std::nullopt;
        const std::optional<std::size_t> best_icon = hit
            ? std::optional<std::size_t>(*hit & 0xFFFFU) : std::nullopt;
        if (best_group && best_icon) {
            const uint32_t packed = *hit;
            const auto& group = processor.layout.groups[*best_group];
            const auto& icon = group.icons[*best_icon];
            // 00453E30 / 1400919F0: a selected repeat-disabled item cannot
            // accept the same action again.
            if (icon.words[13] != 0 && group.words[3] == *best_icon) continue;
            processor.pressed_icon = packed;
            mark_window_composite_dirty(processor.window);
            if ((group.words[15] & 2U) != 0 || (icon.words[48] & 0x20U) != 0)
                processor.pending_icon = packed;
            else accept_extended_icon_input(processor, packed, x, y);
            generated = true;
        }
        if (processor.mode == 0 &&
            processor.basic_layout &&
            !processor.pressed_icon) {
            std::optional<std::size_t> basic_group;
            std::optional<std::size_t> basic_icon;
            uint32_t basic_priority = 0;
            uint32_t basic_sequence = 0;
            for (std::size_t group = 0;
                 group < processor.basic_layout->groups.size();
                 ++group) {
                const BasicIconInputGroupRecord& record =
                    processor.basic_layout->groups[group];
                for (std::size_t icon = 0;
                     icon < record.icons.size(); ++icon) {
                    const BasicIconInputIconRecord& candidate =
                        record.icons[icon];
                    const uint32_t priority =
                        0x8000U + basic_sequence++;
                    if (candidate.words[0] == 0) {
                        continue;
                    }
                    const bool hovered = processor.hovered_icon &&
                        (*processor.hovered_icon >> 16U) == group &&
                        (*processor.hovered_icon & 0xFFFFU) == icon;
                    const int32_t raw_bitmap =
                        basic_icon_bitmap(record, icon, hovered, true);
                    if (raw_bitmap < 0) {
                        continue;
                    }
                    auto surface = graphics_surfaces_.find(
                        static_cast<uint32_t>(raw_bitmap));
                    if (surface == graphics_surfaces_.end()) {
                        continue;
                    }
                    const int32_t left = candidate.render_x;
                    const int32_t top = candidate.render_y;
                    const int32_t absolute_left = window_x + left;
                    const int32_t absolute_top = window_y + top;
                    const int32_t right =
                        absolute_left +
                        static_cast<int32_t>(surface->second.width);
                    const int32_t bottom =
                        absolute_top +
                        static_cast<int32_t>(surface->second.height);
                    if (x < absolute_left || x >= right ||
                        y < absolute_top || y >= bottom) {
                        continue;
                    }
                    // 004511A0 -> child virtual+64 -> 0042FCD0/00420F80:
                    // no explicit mask means a rectangular hit, including
                    // transparent padding and spaces between button letters.
                    if (!input_object_mask_hit(candidate.display_object_id,
                            x - absolute_left, y - absolute_top,
                            surface->second.width, surface->second.height)) {
                        continue;
                    }
                    if (!basic_group ||
                        priority >= basic_priority) {
                        basic_group = group;
                        basic_icon = icon;
                        basic_priority = priority;
                    }
                }
            }
            if (basic_group && basic_icon) {
                const uint32_t packed =
                    (static_cast<uint32_t>(*basic_group) << 16U) |
                    static_cast<uint32_t>(*basic_icon);
                const BasicIconInputIconRecord& selected =
                    processor.basic_layout->groups[*basic_group]
                        .icons[*basic_icon];
                // Basic vtable 00510CFC: action1 in 004501A0 stores
                // the accepted flat hit through 00451B30, then its +14
                // returns1. 004500D0 consequently clears active(+30).
                processor.selected_group = static_cast<int32_t>(*basic_group);
                processor.selected_icon = static_cast<int32_t>(*basic_icon);
                processor.selected_state = 1;
                processor.state[0] = 0;
                processor.pressed_icon = packed;
                processor.state[1] = *basic_group;
                processor.state[2] = *basic_icon;
                processor.state[3] = 1;
                processor.state[4] = static_cast<uint32_t>(
                    x - window_x - selected.render_x);
                processor.state[5] = static_cast<uint32_t>(
                    y - window_y - selected.render_y);
                processor.events.push_back(
                    {0x10000002U, packed,
                     selected.words[5] != 0xFFFFFFFFU ? 1U : 0U});
                generated = true;
            }
        }
    }
    return generated;
}

void VM::accept_extended_icon_input(IconInputProcessor& processor, uint32_t packed,
                                    int32_t x, int32_t y) {
    const auto group = packed >> 16U;
    const auto index = packed & 0xFFFFU;
    const auto& icon = processor.layout.groups[group].icons[index];
    // Recheck on synthesized release actions as well: BP may have changed
    // the selected index while this physical press was pending.
    if (icon.words[13] != 0 && processor.layout.groups[group].words[3] == index) return;
    const auto window = window_objects_.find(processor.window);
    const auto window_x = window == window_objects_.end() ? 0 : window->second.x;
    const auto window_y = window == window_objects_.end() ? 0 : window->second.y;
    processor.selected_group = static_cast<int32_t>(group);
    processor.selected_icon = static_cast<int32_t>(index);
    processor.selected_state = 1;
    processor.state[1] = group;
    processor.state[2] = index;
    processor.state[3] = 1;
    processor.state[4] = static_cast<uint32_t>(x - window_x - icon.render_x);
    processor.state[5] = static_cast<uint32_t>(y - window_y - icon.render_y);
    processor.events.push_back({0x10000007U, packed,
        (processor.state[5] << 16U) | (processor.state[4] & 0xFFFFU)});
    processor.events.push_back({0x10000006U, packed, 1});
    if (processor.layout.words[7] != 0) {
        const std::array<uint32_t, 3> select{0x10000002U, group, index};
        (void)dispatch_icon_input_property_array(processor, select);
    }
}

namespace {
// Original PE32 00479A50: map a descriptor VK back to its polled-mask bit.
uint32_t icon_polled_mask_has_vk(uint32_t mask, uint32_t vk) {
    switch (vk) {
        case 1U: return (mask >> 0U) & 1U;
        case 2U: return (mask >> 1U) & 1U;
        case 4U: return (mask >> 2U) & 1U;
        case 5U: return (mask >> 4U) & 1U;
        case 6U: return (mask >> 5U) & 1U;
        case 14U: return (mask >> 6U) & 1U;
        case 15U: return (mask >> 7U) & 1U;
        case 0xC1U: return (mask >> 8U) & 1U;
        case 0xC2U: return (mask >> 9U) & 1U;
        case 38U: return (mask >> 12U) & 1U;
        case 40U: return (mask >> 13U) & 1U;
        case 37U: return (mask >> 14U) & 1U;
        case 39U: return (mask >> 15U) & 1U;
        case 49U: case 97U: return (mask >> 16U) & 1U;
        case 50U: case 98U: return (mask >> 17U) & 1U;
        case 51U: case 99U: return (mask >> 18U) & 1U;
        case 52U: case 100U: return (mask >> 19U) & 1U;
        case 53U: case 101U: return (mask >> 20U) & 1U;
        case 54U: case 102U: return (mask >> 21U) & 1U;
        case 55U: case 103U: return (mask >> 22U) & 1U;
        case 56U: case 104U: return (mask >> 23U) & 1U;
        case 57U: case 105U: return (mask >> 24U) & 1U;
        case 48U: case 96U: return (mask >> 25U) & 1U;
        case 9U: return (mask >> 30U) & 1U;
        default: return 0U;
    }
}
} // namespace

void VM::service_icon_keyboard_input() {
    // Original 004500D0 + 004501A0 + 00451A50 + 00479A50:
    // Modal icon processors with active(state[0]) != 0 and enabled(value_88) != 0
    // poll mapped keyboard action classes via 004501A0's 8-mode table (words[6] & 7,
    // modes 4..7 from Grp1:0xBF), dispatch actions 3..18, and fall back in default:
    // to 00451A50 per-icon shortcut keys (basic mode word14).
    static constexpr std::array<uint32_t, 24> action_bits = {
        0x00000001U, 0x00000002U, 0x00000004U, 0x00000010U, 0x00000020U,
        0x00000040U, 0x00000080U, 0x00000100U, 0x00000200U, 0x00001000U,
        0x00002000U, 0x00004000U, 0x00008000U, 0x00010000U, 0x00020000U,
        0x00040000U, 0x00080000U, 0x00100000U, 0x00200000U, 0x00400000U,
        0x00800000U, 0x01000000U, 0x02000000U, 0x40000000U,
    };
    static const std::array<std::vector<uint32_t>, 24> default_class_keys = {{
        {1}, {2}, {4}, {5}, {6}, {14}, {15}, {13},
        {32}, {38}, {40}, {37}, {39}, {49, 97}, {50, 98},
        {51, 99}, {52, 100}, {53, 101}, {54, 102},
        {55, 103}, {56, 104}, {57, 105}, {48, 96}, {9},
    }};
    static constexpr std::array<std::array<uint32_t, 24>, 4> builtin_tables = {{
        // Mode 0 (004501A0 iStack_1f8): Up/Down/Tab switch group, Left/Right switch icon.
        {1, 2, 0, 0, 0, 0, 0, 3, 4, 7, 8, 5, 6, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x13},
        // Mode 1 (004501A0 uStack_198): Up/Down switch icon, Left/Right/Tab switch group.
        {1, 2, 0, 0, 0, 0, 0, 3, 4, 5, 6, 7, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x13},
        // Mode 2 (004501A0 uStack_138): 2D grid (Up/Down rows, Left/Right cols).
        {1, 2, 0, 0, 0, 0, 0, 3, 4, 11, 12, 9, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x13},
        // Mode 3 (004501A0 uStack_d8): 2D grid transposed (Up/Down cols, Left/Right rows).
        {1, 2, 0, 0, 0, 0, 0, 3, 4, 9, 10, 11, 12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x13},
    }};

    for (auto& [id, processor] : icon_input_processors_) {
        (void)id;
        const bool configured = processor.mode == 0
            ? bool(processor.basic_layout)
            : !processor.layout.groups.empty();
        if (!configured || processor.state[0] == 0U || processor.value_88 == 0U) {
            continue;
        }
        const uint32_t modal = processor.mode == 0
            ? processor.basic_layout->words[3] : processor.layout.words[3];
        if (modal == 0U) continue;

        const uint32_t key = icon_input_window_key(processor);
        bool blocked_by_capture = false;
        for (const auto& [owner, priority] : icon_input_capture_owners_) {
            (void)owner;
            if (priority > key) {
                blocked_by_capture = true;
                break;
            }
        }
        if (blocked_by_capture || !input_capture_gate(key)) continue;

        const uint32_t disabled_mask = processor.mode == 0
            ? processor.basic_layout->words[5] : processor.layout.words[5];
        const uint32_t nav_mode = (processor.mode == 0
            ? processor.basic_layout->words[6] : processor.layout.words[6]) & 7U;
        std::array<uint32_t, 24> action_table{};
        if (nav_mode < 4U) {
            action_table = builtin_tables[nav_mode];
        } else if (const auto custom = grp1_bf_records_.find(nav_mode);
                   custom != grp1_bf_records_.end()) {
            action_table = custom->second;
        }

        // Poll only mapped keyboard/custom action bits (indices 5..23; mouse
        // buttons 0..4 are handled by click_input / queue_icon_input_at) so
        // unmapped digit/wheel descriptors are not stolen from BP scripts.
        uint32_t polled_mask = 0U;
        for (std::size_t idx = 5; idx < action_bits.size(); ++idx) {
            const uint32_t bit = action_bits[idx];
            if (action_table[idx] == 0U || (disabled_mask & bit) != 0U) {
                continue;
            }
            const auto configured_class = input_classes_.find(bit);
            const auto& descriptors = configured_class == input_classes_.end()
                ? default_class_keys[idx] : configured_class->second;
            for (const uint32_t d : descriptors) {
                if (input_descriptor_result(d) != 0U) {
                    polled_mask |= bit;
                    break;
                }
            }
        }

        // 004501A0:340-351: select first matching non-disabled action in bit order.
        uint32_t action = 0U;
        for (std::size_t idx = 5; idx < action_bits.size(); ++idx) {
            if ((action_bits[idx] & ~disabled_mask & polled_mask) != 0U) {
                action = action_table[idx];
                if (action == 0x13U) {
                    action = ((input_descriptor(0x10U) & 0x8000U) != 0U) ? 7U : 8U;
                }
                break;
            }
        }

        const std::size_t group_count = processor.mode == 0
            ? processor.basic_layout->groups.size()
            : processor.layout.groups.size();
        const int32_t active_group =
            processor.value_3c < group_count
                ? static_cast<int32_t>(processor.value_3c)
                : -1;
        uint32_t selected_icon = 0xFFFFFFFFU;
        int32_t icon_count = 0;
        int32_t cols = 0;
        int32_t rows = 0;
        if (active_group >= 0) {
            const std::size_t g = static_cast<std::size_t>(active_group);
            if (processor.mode == 0) {
                const auto& group = processor.basic_layout->groups[g];
                selected_icon = group.words[2];
                icon_count = static_cast<int32_t>(group.icons.size());
                cols = icon_count;
                rows = icon_count > 0 ? 1 : 0;
            } else {
                const auto& group = processor.layout.groups[g];
                selected_icon = group.words[3];
                icon_count = static_cast<int32_t>(group.icons.size());
                const int32_t raw_cols = static_cast<int32_t>(group.words[1]);
                cols = (raw_cols > 0 && raw_cols <= icon_count) ? raw_cols : icon_count;
                rows = cols > 0 ? ((cols - 1 + icon_count) / cols) : 0;
            }
        }

        const auto try_select_icon = [&](int32_t g_signed, int32_t i_signed) -> bool {
            if (g_signed < 0 || static_cast<std::size_t>(g_signed) >= group_count ||
                i_signed < 0) {
                return false;
            }
            const std::size_t g = static_cast<std::size_t>(g_signed);
            const std::size_t i = static_cast<std::size_t>(i_signed);
            if (processor.mode == 0) {
                auto& group = processor.basic_layout->groups[g];
                if (i >= group.icons.size() || group.icons[i].words[0] == 0U ||
                    group.words[2] == i) {
                    return false;
                }
                const std::array<uint32_t, 3> select{
                    0x10000002U, static_cast<uint32_t>(g), static_cast<uint32_t>(i)};
                return dispatch_icon_input_property_array(processor, select);
            }
            auto& group = processor.layout.groups[g];
            if (i >= group.icons.size() || !icon_accepts_input(group.icons[i]) ||
                group.words[3] == i) {
                return false;
            }
            const std::array<uint32_t, 3> select{
                0x10000002U, static_cast<uint32_t>(g), static_cast<uint32_t>(i)};
            return dispatch_icon_input_property_array(processor, select);
        };
        const auto try_select_group = [&](uint32_t new_g) -> bool {
            if (new_g >= group_count) return false;
            const std::array<uint32_t, 2> select_group{0x10000001U, new_g};
            return dispatch_icon_input_property_array(processor, select_group);
        };
        const auto emit_move = [&](int32_t g_signed, int32_t i_signed, uint32_t delta) {
            processor.events.push_back(
                {0x10000004U,
                 (static_cast<uint32_t>(g_signed) << 16U) |
                     (static_cast<uint32_t>(i_signed) & 0xFFFFU),
                 delta});
        };
        const auto emit_boundary = [&](int32_t g_signed, uint32_t sel, uint32_t delta) {
            processor.events.push_back(
                {0x10000005U,
                 (static_cast<uint32_t>(g_signed) << 16U) | (sel & 0xFFFFU),
                 delta});
        };

        switch (action) {
            case 3U: {
                // Action 3: Enter confirm (004501A0:403-411 -> 00453E30 + 00453F60(g, i, 0)).
                if (active_group >= 0 && selected_icon != 0xFFFFFFFFU &&
                    selected_icon < static_cast<uint32_t>(icon_count)) {
                    const uint32_t g = static_cast<uint32_t>(active_group);
                    const uint32_t target = (g << 16U) | selected_icon;
                    if (processor.mode == 0) {
                        const auto& icon = processor.basic_layout->groups[g].icons[selected_icon];
                        processor.selected_group = active_group;
                        processor.selected_icon = static_cast<int32_t>(selected_icon);
                        processor.selected_state = 0;
                        processor.state[0] = 0;
                        processor.state[1] = g;
                        processor.state[2] = selected_icon;
                        processor.state[3] = 0;
                        processor.state[4] = 0;
                        processor.state[5] = 0;
                        processor.events.push_back(
                            {0x10000002U, target,
                             icon.words[5] != 0xFFFFFFFFU ? 1U : 0U});
                    } else {
                        const auto& icon = processor.layout.groups[g].icons[selected_icon];
                        if (icon.words[13] == 0U ||
                            processor.layout.groups[g].words[3] != selected_icon) {
                            processor.selected_group = active_group;
                            processor.selected_icon = static_cast<int32_t>(selected_icon);
                            processor.selected_state = 0;
                            processor.state[1] = g;
                            processor.state[2] = selected_icon;
                            processor.state[3] = 0;
                            processor.events.push_back({0x10000006U, target, 0U});
                        }
                    }
                }
                break;
            }
            case 4U: {
                // Action 4: Space cancel (004501A0:412-418 -> vtable+0x30(-1, 0)).
                processor.selected_group = -1;
                processor.selected_icon = -1;
                processor.selected_state = 0;
                processor.state[1] = 0xFFFFFFFFU;
                processor.state[2] = 0xFFFFFFFFU;
                processor.state[3] = 0;
                if (processor.mode == 0) {
                    processor.state[0] = 0;
                    processor.events.push_back({0x10000002U, 0xFFFFFFFFU, 0U});
                } else {
                    processor.events.push_back({0x10000006U, 0xFFFFFFFFU, 0U});
                }
                break;
            }
            case 5U: {
                // Action 5: previous icon in active group, wrapping (004501A0:419-441).
                if (active_group >= 0 && icon_count > 0) {
                    int32_t cur = static_cast<int32_t>(selected_icon);
                    for (int32_t step = 0; step < icon_count; ++step) {
                        int32_t cand = cur - 1;
                        if (cand < 0 || cand >= icon_count) cand = icon_count - 1;
                        if (try_select_icon(active_group, cand)) {
                            emit_move(active_group, cand, 0xFFFFFFFFU);
                            break;
                        }
                        cur = cand;
                    }
                }
                break;
            }
            case 6U: {
                // Action 6: next icon in active group, wrapping (004501A0:442-459).
                if (active_group >= 0 && icon_count > 0) {
                    int32_t cur = static_cast<int32_t>(selected_icon);
                    for (int32_t step = 0; step < icon_count; ++step) {
                        int32_t cand = cur + 1;
                        if (cand < 0 || cand >= icon_count) cand = 0;
                        if (try_select_icon(active_group, cand)) {
                            emit_move(active_group, cand, 1U);
                            break;
                        }
                        cur = cand;
                    }
                }
                break;
            }
            case 7U: {
                // Action 7: previous group, wrapping (004501A0:460-479).
                const int32_t gcount = static_cast<int32_t>(group_count);
                int32_t cur = active_group;
                for (int32_t step = 0; step < gcount; ++step) {
                    int32_t cand = cur - 1;
                    if (cand < 0 || cand >= gcount) cand = gcount - 1;
                    if (try_select_group(static_cast<uint32_t>(cand))) {
                        processor.events.push_back(
                            {0x10000003U, static_cast<uint32_t>(cand), 0xFFFFFFFFU});
                        break;
                    }
                    cur = cand;
                }
                break;
            }
            case 8U: {
                // Action 8: next group, wrapping (004501A0:480-498).
                const int32_t gcount = static_cast<int32_t>(group_count);
                int32_t cur = active_group;
                for (int32_t step = 0; step < gcount; ++step) {
                    int32_t cand = cur + 1;
                    if (cand < 0 || cand >= gcount) cand = 0;
                    if (try_select_group(static_cast<uint32_t>(cand))) {
                        processor.events.push_back(
                            {0x10000003U, static_cast<uint32_t>(cand), 1U});
                        break;
                    }
                    cur = cand;
                }
                break;
            }
            case 9U: {
                // Action 9: previous column in current row, wrapping (004501A0:499-522).
                if (active_group >= 0 && cols > 0) {
                    int32_t cur = static_cast<int32_t>(selected_icon);
                    for (int32_t step = 0; step < cols; ++step) {
                        int32_t col = cur % cols;
                        if (col < 1) col = cols;
                        cur = cols * (cur / cols) + col - 1;
                        if (try_select_icon(active_group, cur)) {
                            emit_move(active_group, cur, 0xFFFFU);
                            break;
                        }
                    }
                }
                break;
            }
            case 10U: {
                // Action 10: next column in current row, wrapping (004501A0:523-545).
                if (active_group >= 0 && cols > 0) {
                    int32_t cur = static_cast<int32_t>(selected_icon);
                    for (int32_t step = 0; step < cols; ++step) {
                        const int32_t col = cur % cols;
                        const int32_t next_col = (col + 1 < cols) ? (col + 1) : 0;
                        cur = cur + (next_col - col);
                        if (try_select_icon(active_group, cur)) {
                            emit_move(active_group, cur, 1U);
                            break;
                        }
                    }
                }
                break;
            }
            case 11U: {
                // Action 11: previous row in current column, wrapping (004501A0:546-568).
                if (active_group >= 0 && cols > 0 && rows > 0) {
                    int32_t cur = static_cast<int32_t>(selected_icon);
                    for (int32_t step = 0; step < rows; ++step) {
                        int32_t row = cur / cols;
                        if (row < 1) row = rows;
                        cur = (row - 1) * cols + (cur % cols);
                        if (try_select_icon(active_group, cur)) {
                            emit_move(active_group, cur, 0xFFFF0000U);
                            break;
                        }
                    }
                }
                break;
            }
            case 12U: {
                // Action 12: next row in current column, wrapping (004501A0:569-593).
                if (active_group >= 0 && cols > 0 && rows > 0) {
                    int32_t cur = static_cast<int32_t>(selected_icon);
                    for (int32_t step = 0; step < rows; ++step) {
                        const int32_t next_row = (cur / cols + 1 < rows) ? (cur / cols + 1) : 0;
                        cur = next_row * cols + (cur % cols);
                        if (try_select_icon(active_group, cur)) {
                            emit_move(active_group, cur, 0x10000U);
                            break;
                        }
                    }
                }
                break;
            }
            case 13U: {
                // Action 13: previous icon, non-wrapping (004501A0:594-606).
                if (active_group >= 0) {
                    const int32_t cur = static_cast<int32_t>(selected_icon);
                    if (cur > 0 && try_select_icon(active_group, cur - 1)) {
                        emit_move(active_group, cur - 1, 0xFFFFFFFFU);
                    } else {
                        emit_boundary(active_group, selected_icon, 0xFFFFFFFFU);
                    }
                }
                break;
            }
            case 14U: {
                // Action 14: next icon, non-wrapping (004501A0:607-618).
                if (active_group >= 0) {
                    const int32_t cand = static_cast<int32_t>(selected_icon) + 1;
                    if (try_select_icon(active_group, cand)) {
                        emit_move(active_group, cand, 1U);
                    } else {
                        emit_boundary(active_group, selected_icon, 1U);
                    }
                }
                break;
            }
            case 15U: {
                // Action 15: previous column in row, non-wrapping (004501A0:619-636).
                if (active_group >= 0 && cols > 0) {
                    const int32_t cur = static_cast<int32_t>(selected_icon);
                    const int32_t row = cur / cols;
                    int32_t col = cur % cols;
                    bool moved = false;
                    while (col >= 1) {
                        --col;
                        const int32_t cand = row * cols + col;
                        if (try_select_icon(active_group, cand)) {
                            emit_move(active_group, cand, 0xFFFFU);
                            moved = true;
                            break;
                        }
                    }
                    if (!moved) emit_boundary(active_group, selected_icon, 0xFFFFU);
                }
                break;
            }
            case 16U: {
                // Action 16: next column in row, non-wrapping (004501A0:637-657).
                if (active_group >= 0 && cols > 0) {
                    const int32_t cur = static_cast<int32_t>(selected_icon);
                    const int32_t row = cur / cols;
                    bool moved = false;
                    for (int32_t col = cur % cols + 1; col < cols; ++col) {
                        const int32_t cand = row * cols + col;
                        if (try_select_icon(active_group, cand)) {
                            emit_move(active_group, cand, 1U);
                            moved = true;
                            break;
                        }
                    }
                    if (!moved) emit_boundary(active_group, selected_icon, 1U);
                }
                break;
            }
            case 17U: {
                // Action 17: previous row in column, non-wrapping (004501A0:658-675).
                if (active_group >= 0 && cols > 0) {
                    const int32_t cur = static_cast<int32_t>(selected_icon);
                    const int32_t col = cur % cols;
                    int32_t row = cur / cols;
                    bool moved = false;
                    while (row >= 1) {
                        --row;
                        const int32_t cand = row * cols + col;
                        if (try_select_icon(active_group, cand)) {
                            emit_move(active_group, cand, 0xFFFF0000U);
                            moved = true;
                            break;
                        }
                    }
                    if (!moved) emit_boundary(active_group, selected_icon, 0xFFFF0000U);
                }
                break;
            }
            case 18U: {
                // Action 18: next row in column, non-wrapping (004501A0:676-697).
                if (active_group >= 0 && cols > 0 && rows > 0) {
                    const int32_t cur = static_cast<int32_t>(selected_icon);
                    const int32_t col = cur % cols;
                    bool moved = false;
                    for (int32_t row = cur / cols + 1; row < rows; ++row) {
                        const int32_t cand = row * cols + col;
                        if (try_select_icon(active_group, cand)) {
                            emit_move(active_group, cand, 0x10000U);
                            moved = true;
                            break;
                        }
                    }
                    if (!moved) emit_boundary(active_group, selected_icon, 0x10000U);
                }
                break;
            }
            default: {
                // 004501A0:698-704 -> 00451A50: basic mode per-icon shortcut keys (word14).
                if (processor.mode == 0 && processor.basic_layout) {
                    bool triggered = false;
                    for (std::size_t g = 0; g < processor.basic_layout->groups.size() && !triggered; ++g) {
                        const auto& group = processor.basic_layout->groups[g];
                        for (std::size_t i = 0; i < group.icons.size(); ++i) {
                            const auto& icon = group.icons[i];
                            if (icon.words[0] == 0U) continue;
                            const uint32_t raw_vk = icon.words[14];
                            const uint32_t vk = raw_vk & 0x7FFFFFFFU;
                            if (vk == 0U || vk >= 256U) continue;
                            const bool repeat = (raw_vk & 0x80000000U) != 0U &&
                                input_descriptor_repeat_ready(vk);
                            const bool pressed = input_descriptor_result(vk) != 0U ||
                                icon_polled_mask_has_vk(polled_mask, vk) != 0U;
                            if (!pressed && !repeat) continue;
                            const uint32_t packed =
                                (static_cast<uint32_t>(g) << 16U) | static_cast<uint32_t>(i);
                            processor.selected_group = static_cast<int32_t>(g);
                            processor.selected_icon = static_cast<int32_t>(i);
                            processor.selected_state = 0;
                            processor.state[0] = 0;
                            processor.state[1] = static_cast<uint32_t>(g);
                            processor.state[2] = static_cast<uint32_t>(i);
                            processor.state[3] = 0;
                            processor.state[4] = 0;
                            processor.state[5] = 0;
                            processor.events.push_back(
                                {0x10000002U, packed,
                                 icon.words[5] != 0xFFFFFFFFU ? 1U : 0U});
                            triggered = true;
                            break;
                        }
                    }
                }
                break;
            }
        }
    }
}

} // namespace bgiplayer
