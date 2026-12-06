#pragma once

#include <string_view>

namespace litrity::detail
{
inline constexpr std::string_view kStandardOrderSource = R"litrity(
global struct Sort
    indices:u64[];
    scratch:u64[];
    width:u64;
    left:u64;
    middle:u64;
    right:u64;
    limit:u64;
    write:u64;
    awaiting:bool;
Sort end

fn runEnd(start:u64, width:u64, count:u64)->u64
    return start + math.min(width, count - start);
runEnd end

fn openRun(state:ref Sort, start:u64)
    local count:u64 = state.indices.length;
    state.write = start;
    state.left = start;
    state.middle = runEnd(start, state.width, count);
    state.right = state.middle;
    state.limit = runEnd(state.middle, state.width, count);
openRun end

global fn beginSort(count:u64)->Sort
    local indices:u64[] = [];
    indices.resize(count, u64(0));
    indices.iota(u64(0));
    local scratch:u64[] = [];
    if count > u64(1)
        scratch.resize(count, u64(0));
    if end
    local state:Sort
        indices = indices;
        scratch = scratch;
        width = 1;
        left = 0;
        middle = 0;
        right = 0;
        limit = 0;
        write = 0;
        awaiting = false;
    state end
    openRun(ref(state), u64(0));
    return state;
beginSort end

// The caller compares the records at the two indices. A repeated request
// before an answer returns the same pair. Completion preserves both outputs.
global fn nextPair(state:ref Sort, first:ref u64, second:ref u64)->bool
    local count:u64 = state.indices.length;
    while state.width < count
        if state.left < state.middle && state.right < state.limit
            first = state.indices[state.left];
            second = state.indices[state.right];
            state.awaiting = true;
            return true;
        if end
        // One run is exhausted. Copy its partner's remaining contiguous range.
        local start:u64 = state.right;
        if state.left < state.middle
            start = state.left;
        if end
        state.scratch.copyFrom(const ref(state.indices), state.write, start, state.limit - state.write);
        if state.limit == count
            local old:u64[] = state.indices;
            state.indices = state.scratch;
            state.scratch = old;
            state.width = runEnd(state.width, state.width, count);
            openRun(state, u64(0));
        else
            local startNext:u64 = state.limit;
            openRun(state, startNext);
        if end
    while end
    return false;
nextPair end

global fn acceptPair(state:ref Sort, comparison:i32)
    assert(state.awaiting);
    if comparison <= 0
        state.scratch[state.write] = state.indices[state.left];
        state.left += u64(1);
    else
        state.scratch[state.write] = state.indices[state.right];
        state.right += u64(1);
    if end
    state.write += u64(1);
    state.awaiting = false;
acceptPair end

global fn permutation(state:const ref Sort)->u64[]
    assert(state.width >= state.indices.length);
    return state.indices;
permutation end

global struct SwapPlan
    pending:u64[];
    anchor:u64;
    cursor:u64;
SwapPlan end

global fn beginSwaps(state:const ref Sort)->SwapPlan
    local plan:SwapPlan
        pending = permutation(state);
        anchor = 0;
        cursor = 0;
    plan end
    return plan;
beginSwaps end

// Follow each permutation cycle once. The caller swaps its two typed records.
global fn nextSwap(plan:ref SwapPlan, left:ref u64, right:ref u64)->bool
    while plan.anchor < plan.pending.length
        local next:u64 = plan.pending[plan.cursor];
        if next != plan.cursor
            plan.pending[plan.cursor] = plan.cursor;
        if end
        if next == plan.anchor
            plan.anchor++;
            plan.cursor = plan.anchor;
        else
            left = plan.cursor;
            right = next;
            plan.cursor = next;
            return true;
        if end
    while end
    return false;
nextSwap end

global struct Search
    low:u64;
    past:u64;
    found:bool;
Search end

global fn beginSearch(count:u64)->Search
    local state:Search
        low = 0;
        past = count;
        found = false;
    state end
    return state;
beginSearch end

fn midpoint(low:u64, past:u64)->u64
    return low + (past - low) / u64(2);
midpoint end

global fn nextProbe(state:const ref Search, index:ref u64)->bool
    if state.low == state.past
        return false;
    if end
    index = midpoint(state.low, state.past);
    return true;
nextProbe end

// Supply the comparison of the element at the probe with the search key.
global fn acceptProbe(state:ref Search, comparison:i32)
    assert(state.low < state.past);
    local middle:u64 = midpoint(state.low, state.past);
    if comparison < 0
        state.low = middle + u64(1);
    else
        state.past = middle;
        if comparison == 0
            state.found = true;
        if end
    if end
acceptProbe end

global fn insertionIndex(state:const ref Search)->u64
    assert(state.low == state.past);
    return state.low;
insertionIndex end

global fn tryMatch(state:const ref Search, index:ref u64)->bool
    assert(state.low == state.past);
    if !state.found
        return false;
    if end
    index = state.low;
    return true;
tryMatch end
)litrity";
}
