#include "game/Layout.h"

#include "bindings/Bindings.h"
#include "bindings/Names.h"
#include "core/Log.h"
#include "game/Registry.h"
#include "memory/Mem.h"
#include "memory/Rtti.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

// Each member is the one offset where every block the game is known for reads as it is known to: a BlockLegacy's
// permutations a vector of Blocks (their RTTI says so) with its default state right after it, a Block's serialization
// id its CompoundTag (by the vtable), the description ids, the scalars of the default states (stone's hardness 1.5,
// obsidian's resistance 1200, glowstone's light 15, ...), the drop strategy an object whose class names it a drop
// strategy. Where more than one offset fits, none is taken. The game's operator delete is where the deleting destructors
// of CompoundTag and Item go once they have destroyed (both, one target).

namespace bdg::game {

namespace n = bindings::names;
using memory::readPtr;

namespace {

using Fits = std::function<bool(std::int64_t)>;

// the one offset in [from, to) by `step` that fits; -1 when none or several do
std::int64_t onlyOffset(std::int64_t from, std::int64_t to, std::int64_t step, Fits const& fits, std::string& why, char const* what) {
    std::vector<std::int64_t> found;
    for (std::int64_t off = from; off < to; off += step) {
        if (fits(off)) {
            found.push_back(off);
        }
    }
    if (found.size() == 1) {
        return found[0];
    }
    std::string list;
    for (std::int64_t off : found) {
        list += std::format(" +0x{:X}", off);
    }
    why = std::format("{}: {} offsets fit{}", what, found.size(), list);
    return -1;
}

class Finder {
public:
    explicit Finder(World const& world) {
        forEachBlockType(world.blockTypeMap, [&](std::string const& name, std::uintptr_t type) { mTypes.emplace(name, type); });
    }

    std::uintptr_t type(char const* name) const {
        auto const it = mTypes.find(std::string("minecraft:") + name);
        return it == mTypes.end() ? 0 : it->second;
    }

    // the default state of a type, once the permutations are found
    std::uintptr_t state(char const* name) const { return type(name) ? defaultState(type(name)) : 0; }

private:
    std::map<std::string, std::uintptr_t> mTypes;
};

std::int64_t permutationsAt(Finder const& f, std::uintptr_t blockVtable, std::string& why) {
    auto isVector = [&](std::uintptr_t type, std::int64_t off) {
        std::uintptr_t const begin = readPtr(type, off), end = readPtr(type, off + 8), capacity = readPtr(type, off + 16), byDefault = readPtr(type, off + 24);
        if (!type || !begin || end <= begin || capacity < end || (end - begin) % 8 || (end - begin) / 8 > 4096) {
            return false;
        }
        // a type's permutations may leave states out (null: a torch's 8 for its 6 directions)
        bool hasDefault = false;
        for (std::uintptr_t at = begin; at < end; at += 8) {
            std::uintptr_t const block = readPtr(at);
            if (block && readPtr(block) != blockVtable) {
                return false;
            }
            hasDefault |= block && block == byDefault;
        }
        return hasDefault;
    };
    std::int64_t const found = onlyOffset(
        8, 0x800, 8,
        [&](std::int64_t off) { return isVector(f.type("stone"), off) && isVector(f.type("dirt"), off) && isVector(f.type("glass"), off) && isVector(f.type("torch"), off); }, why,
        "BlockLegacy::mBlockPermutations");
    if (found < 0) {
        // what stone holds that is shaped like a vector of pointers: where it is, how many, the class of the first
        std::uintptr_t const stone = f.type("stone");
        why += std::format(" (stone 0x{:X}, Block's vtable rva 0x{:X}:", stone, blockVtable - memory::imageBase());
        for (std::int64_t off = 8, shown = 0; off < 0x800 && shown < 8; off += 8) {
            std::uintptr_t const begin = readPtr(stone, off), end = readPtr(stone, off + 8), capacity = readPtr(stone, off + 16);
            if (!begin || end <= begin || capacity < end || (end - begin) % 8 || (end - begin) / 8 > 64) {
                continue;
            }
            std::uintptr_t const first = readPtr(begin);
            why += std::format(" +0x{:X}: {} of {} (vtable rva 0x{:X})", off, (end - begin) / 8, memory::classOf(first), readPtr(first) - memory::imageBase());
            ++shown;
        }
        why += ")";
    }
    return found;
}

std::int64_t floatAt(Finder const& f, std::initializer_list<std::pair<char const*, float>> known, std::string& why, char const* what) {
    return onlyOffset(
        8, 0x200, 4,
        [&](std::int64_t off) {
            for (auto const& [name, value] : known) {
                if (!f.state(name) || memory::read<float>(f.state(name), off) != value) {
                    return false;
                }
            }
            return true;
        },
        why, what);
}

std::int64_t byteAt(Finder const& f, std::initializer_list<std::pair<char const*, int>> known, std::string& why, char const* what) {
    return onlyOffset(
        8, 0x200, 1,
        [&](std::int64_t off) {
            for (auto const& [name, value] : known) {
                if (!f.state(name) || memory::read<std::uint8_t>(f.state(name), off) != value) {
                    return false;
                }
            }
            return true;
        },
        why, what);
}

// the targets of the `call rel32`s and `jmp rel32`s in the first bytes of a deleting destructor (slot 1): one is operator
// delete, once it has destroyed the object (a tail call, or from 1.26.60.25 a call where it has an exception path)
std::vector<std::uintptr_t> targetsOfDestructor(std::uintptr_t vtable) {
    std::vector<std::uintptr_t> out;
    std::uintptr_t const        fn = readPtr(vtable, 8);
    std::uint8_t                code[96];
    if (!memory::inImage(fn) || !memory::safeRead(reinterpret_cast<void const*>(fn), code, sizeof code)) {
        return out;
    }
    for (std::size_t i = 0; i + 5 <= sizeof code; ++i) {
        if (code[i] == 0xE8 || code[i] == 0xE9) {
            std::int32_t rel;
            std::memcpy(&rel, code + i + 1, 4);
            if (std::uintptr_t const target = fn + i + 5 + static_cast<std::intptr_t>(rel); memory::inImage(target)) {
                out.push_back(target);
            }
        }
    }
    return out;
}

// the one target CompoundTag's and Item's deleting destructors both call or jump to
std::uintptr_t operatorDelete(std::uintptr_t tagVtable, std::uintptr_t itemVtable) {
    std::vector<std::uintptr_t> common;
    for (std::uintptr_t a : targetsOfDestructor(tagVtable)) {
        for (std::uintptr_t b : targetsOfDestructor(itemVtable)) {
            if (a == b && std::ranges::find(common, a) == common.end()) {
                common.push_back(a);
            }
        }
    }
    return common.size() == 1 ? common[0] : 0;
}

// The vtable of a Block, where the build has no RTTI to find it by (1.26.70's Linux server keeps none): every BlockLegacy
// keeps its states as a vector of Blocks, and every Block's first qword is that one vtable, so the vector whose pointers
// all start with the same image vtable says which it is. The most agreed on across the block types wins.
std::uintptr_t blockVtableByShape(std::uintptr_t map) {
    std::map<std::uintptr_t, int> counts;
    int                           types = 0;
    forEachBlockType(map, [&](std::string const&, std::uintptr_t type) {
        if (++types > 32) {
            return;
        }
        for (std::int64_t off = 8; off <= 0x600; off += 8) {
            std::uintptr_t const begin = readPtr(type, off), end = readPtr(type, off + 8);
            std::uintptr_t const count = begin < 0x10000 || end <= begin || (end - begin) % 8 ? 0 : (end - begin) / 8;
            if (count < 1 || count > 64) {
                continue;
            }
            std::uintptr_t common = 0;
            bool           fits   = true;
            for (std::uintptr_t at = begin; at < end && fits; at += 8) {
                std::uintptr_t const state = readPtr(at);
                std::uintptr_t const vt    = state >= 0x10000 ? readPtr(state) : 0;
                fits                       = vt && memory::inImage(vt);
                if (fits) {
                    if (!common) {
                        common = vt;
                    } else if (vt != common) {
                        fits = false;
                    }
                }
            }
            if (fits) {
                ++counts[common];
            }
        }
    });
    std::uintptr_t best  = 0;
    int            votes = 0;
    for (auto const& [vt, n] : counts) {
        if (n > votes) {
            best  = vt;
            votes = n;
        }
    }
    return votes >= 2 ? best : 0;
}

// whether `tag` reads as a block state's serialization CompoundTag: { vtable; std::map<std::string, Tag> } of name,
// states and version
bool isStateTag(std::uintptr_t tag) {
    std::uintptr_t const map = tag + 8;
    if (memory::treeSize(map) != 3) {
        return false;
    }
    std::set<std::string> keys;
    memory::forEachTreeNode(map, [&](std::uintptr_t node) { keys.insert(memory::readString(node + memory::TreeValue)); });
    return keys == std::set<std::string>{"name", "states", "version"};
}

// The vtable of a CompoundTag, where the build has no RTTI: a Block keeps its serialization id, a CompoundTag, so its
// vtable is the one image vtable every state holds at one offset, the object there reading as one.
std::uintptr_t tagVtableByShape(std::uintptr_t map, std::uintptr_t blockVtable) {
    std::vector<std::uintptr_t> states;
    forEachBlockType(map, [&](std::string const&, std::uintptr_t type) {
        if (states.size() >= 32) {
            return;
        }
        for (std::int64_t off = 8; off <= 0x600; off += 8) {
            std::uintptr_t const begin = readPtr(type, off), end = readPtr(type, off + 8);
            std::uintptr_t const count = begin < 0x10000 || end <= begin || (end - begin) % 8 ? 0 : (end - begin) / 8;
            if (count < 1 || count > 64 || readPtr(begin) == 0 || readPtr(readPtr(begin)) != blockVtable) {
                continue;
            }
            for (std::uintptr_t at = begin; at < end && states.size() < 32; at += 8) {
                if (readPtr(readPtr(at)) == blockVtable) {
                    states.push_back(readPtr(at));
                }
            }
            break;
        }
    });
    std::map<std::pair<std::int64_t, std::uintptr_t>, int> votes;
    for (std::uintptr_t state : states) {
        for (std::int64_t off = 8; off <= 0x400; off += 8) {
            std::uintptr_t const vt = readPtr(state, off);
            if (vt && vt != blockVtable && memory::inImage(vt) && isStateTag(state + off)) {
                ++votes[{off, vt}];
            }
        }
    }
    std::int64_t   bestOff = -1;
    std::uintptr_t bestVt  = 0;
    int            every   = 0;
    for (auto const& [key, n] : votes) {
        if (static_cast<std::size_t>(n) == states.size()) {
            ++every;
            bestOff = key.first;
            bestVt  = key.second;
        }
    }
    if (states.size() >= 3 && every == 1) {
        log::info("layout: no RTTI, so CompoundTag's vtable is 0x{:X} (rva 0x{:X}), at +0x{:X} of the states", bestVt, bestVt - memory::imageBase(), bestOff);
        return bestVt;
    }
    return 0;
}

}

std::string findLayout(World const& world) {
    auto& r = bindings::current();
    if (!std::as_const(r).variant(n::LayoutByContent, 0)) {
        return "";
    }
    std::uintptr_t       blockVtable = memory::vtableOf("5Block"), tagVtable = memory::vtableOf("11CompoundTag");
    std::uintptr_t const itemVtable = memory::vtableOf("4Item");
    bool const           rtti       = blockVtable != 0;
    // a build without RTTI (1.26.70's Linux server): the block types and their states say which vtables they are
    if (!rtti) {
        blockVtable = blockVtableByShape(world.blockTypeMap);
        if (!blockVtable) {
            return "no Block vtable: no RTTI, and no vtable the BlockLegacy states share";
        }
        log::info("layout: no RTTI, so Block's vtable is 0x{:X} (rva 0x{:X})", blockVtable, blockVtable - memory::imageBase());
        tagVtable = tagVtableByShape(world.blockTypeMap, blockVtable);
        if (!tagVtable) {
            return "no CompoundTag vtable: no RTTI, and no vtable at one offset of every state";
        }
    }
    Finder const f(world);
    std::string  why;
    auto         found = [&](char const* name, std::int64_t off) {
        if (off < 0 || std::as_const(r).offset(name) >= 0) {
            return;
        }
        r.foundOffset(name, off);
        log::info("layout: {} at +0x{:X}", name, off);
    };

    std::int64_t const permsAt = permutationsAt(f, blockVtable, why);
    found(n::BlockTypePermutations, permsAt);
    if (!why.empty()) {
        return why;
    }
    found(n::BlockSerializationId, onlyOffset(
                                       8, 0x400, 8,
                                       [&](std::int64_t off) {
                                           return readPtr(f.state("stone"), off) == tagVtable && readPtr(f.state("dirt"), off) == tagVtable &&
                                                  readPtr(f.state("glass"), off) == tagVtable;
                                       },
                                       why, "Block::mSerializationId"));
    found(n::BlockTypeDescriptionId,
          onlyOffset(
              8, 0x800, 8,
              [&](std::int64_t off) { return memory::readString(f.type("obsidian") + off) == "tile.obsidian" && memory::readString(f.type("glass") + off) == "tile.glass"; }, why,
              "BlockLegacy::mDescriptionId"));
    found(n::BlockDestroySpeed, floatAt(f, {{"stone", 1.5f}, {"dirt", 0.5f}, {"obsidian", 35.0f}, {"bedrock", -1.0f}, {"glass", 0.3f}}, why, "Block::mDestroySpeed"));
    found(n::BlockExplosionResistance,
          floatAt(f, {{"stone", 6.0f}, {"dirt", 0.5f}, {"obsidian", 1200.0f}, {"bedrock", 3600000.0f}, {"glass", 0.3f}}, why, "Block::mExplosionResistance"));
    found(n::BlockLightEmission, byteAt(f, {{"glowstone", 15}, {"torch", 14}, {"redstone_torch", 7}, {"stone", 0}, {"glass", 0}}, why, "Block::mLightEmission"));
    // not ice's: 3 until 1.26.70, then 1
    found(n::BlockLightDampening, byteAt(f, {{"stone", 15}, {"glowstone", 15}, {"glass", 0}, {"air", 0}, {"oak_leaves", 1}, {"flowing_water", 2}, {"beacon", 14}, {"torch", 0}},
                                         why, "Block::mLightBlock"));
    found(n::BlockTypeDropStrategy, onlyOffset(
                                        8, 0x800, 8,
                                        [&](std::int64_t off) {
                                            // a DropStrategy by its class name; without RTTI, one object of a vtable stone, dirt
                                            // and obsidian share, 0xF8 after the permutations as on the builds that keep RTTI
                                            // (1.21.20: +0x298 and +0x390, 1.21.60: +0x280 and +0x378, 1.26.10: +0x230 and +0x328)
                                            if (!rtti && permsAt >= 0 && off != permsAt + 0xF8) {
                                                return false;
                                            }
                                            std::uintptr_t common = 0;
                                            for (char const* name : {"stone", "dirt", "obsidian"}) {
                                                std::uintptr_t const strategy = readPtr(f.type(name), off);
                                                if (strategy < 0x10000 || memory::inImage(strategy)) {
                                                    return false;
                                                }
                                                if (rtti) {
                                                    if (memory::classOf(strategy).find("DropStrategy") == std::string::npos) {
                                                        return false;
                                                    }
                                                    continue;
                                                }
                                                std::uintptr_t const vt = readPtr(strategy);
                                                if (!vt || !memory::inImage(vt) || !memory::inImage(readPtr(vt)) || !memory::inImage(readPtr(vt, 8))) {
                                                    return false;
                                                }
                                                if (!common) {
                                                    common = vt;
                                                } else if (vt != common) {
                                                    return false;
                                                }
                                            }
                                            return true;
                                        },
                                        why, "BlockLegacy::mResourceDropsStrategy"));
    if (!why.empty()) {
        return why;
    }

    // without RTTI there is no Item vtable to tell it by: what the game allocates for the agent is left, as where the
    // build imports it
    if (!r.has(n::OperatorDelete) && rtti) {
        std::uintptr_t const found = operatorDelete(tagVtable, itemVtable);
        if (!found) {
            return "operator delete: CompoundTag's and Item's deleting destructors do not call or jump to one function";
        }
        r.foundFunction(n::OperatorDelete, found);
        log::info("layout: operator delete at rva 0x{:X}", found - memory::imageBase());
    }
    return "";
}

}
