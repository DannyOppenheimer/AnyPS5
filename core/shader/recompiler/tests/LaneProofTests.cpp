#include "SpirvBackend/SpirvLaneProof.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

using ShaderRecompiler::LaneProof;
using Node = LaneProof::Node;
using Literal = LaneProof::Literal;

int failures = 0;

void expect(bool actual, bool expected, const char* name) {
    if (actual == expected) return;
    ++failures;
    std::fprintf(stderr, "%s: expected %s\n", name, expected ? "a proof" : "no proof");
}

enum Loop : std::uint32_t { Entry, Header, Body, Latch, Merge };

LaneProof loopProof() {
    return LaneProof({Entry, Entry, Header, Body, Header});
}

void testPropositions() {
    LaneProof proof({0u});
    const auto a = proof.Atom(0u, true);
    const auto b = proof.Atom(0u, true);
    const auto c = proof.Atom(0u, true);
    expect(proof.Implies(proof.And(a, b), a), true, "a conjunction implies its part");
    expect(proof.Implies(a, proof.And(a, b)), false, "a part does not imply the conjunction");
    expect(proof.Implies(proof.Select(c, a, LaneProof::False), c), true, "a value chosen under a condition implies the condition");
    expect(proof.Implies(proof.Select(c, a, b), proof.Or(a, b)), true, "a choice implies one of its values");
    expect(proof.Implies(proof.Select(c, a, b), a), false, "a choice does not imply its first value");
    expect(proof.Implies(proof.Not(proof.Or(a, b)), proof.Not(a)), true, "neither implies not the first");
    expect(proof.Implies(proof.And(proof.Or(a, b), proof.Not(a)), b), true, "one of two without the first is the second");
    const auto x = proof.Atom(0u, false);
    const auto y = proof.Atom(0u, false);
    const Literal inactive[]{{a, false}};
    expect(proof.Equal(proof.Select(a, x, y), y, inactive), true, "a guarded write keeps the old value of an inactive lane");
    expect(proof.Equal(proof.Select(b, x, y), y, inactive), false, "a write under another guard may change it");
    expect(proof.Equal(proof.Select(proof.And(a, b), x, y), y, inactive), true, "a narrower guard keeps it too");
    expect(proof.Equal(proof.Select(proof.Or(a, b), x, y), y, inactive), false, "a wider guard does not");
}

void testLoopMask() {
    auto proof = loopProof();
    const auto mask = proof.Phi(Header, true);
    const auto cond = proof.Atom(Body, true);
    const auto back = proof.And(mask, cond);
    proof.SetEdges(mask, {{Entry, LaneProof::True}, {Latch, back}});
    expect(proof.Implies(back, mask), true, "a mask that only shrinks");
    const auto other = proof.Phi(Header, true);
    proof.SetEdges(other, {{Entry, LaneProof::True}, {Latch, proof.And(other, proof.And(mask, cond))}});
    expect(proof.Implies(other, mask), true, "two masks that shrink together");
    const auto wider = proof.Phi(Header, true);
    proof.SetEdges(wider, {{Entry, LaneProof::True}, {Latch, mask}});
    expect(proof.Implies(mask, wider), true, "a mask of the previous pass is wider");
    expect(proof.Implies(wider, mask), false, "a mask of the previous pass does not imply this pass's");
}

void testClaimsAreNotReusedAfterFailing() {
    auto proof = loopProof();
    const auto start = proof.Atom(Entry, true);
    const auto left = proof.Atom(Entry, true);
    const auto right = proof.Atom(Entry, true);
    const auto mask = proof.Phi(Header, true);
    proof.SetEdges(mask, {{Entry, start}, {Latch, mask}});
    expect(proof.Implies(mask, proof.And(left, right)), false, "an unrelated conjunction is not implied by a loop value");
    expect(proof.Implies(mask, start), true, "a loop value that never changes is its start");
}

void testValuesOfOtherPasses() {
    auto proof = loopProof();
    const auto mask = proof.Phi(Header, true);
    const auto test = proof.Atom(Body, true);
    proof.SetEdges(mask, {{Entry, LaneProof::False}, {Latch, test}});
    expect(proof.Implies(mask, test), false, "the last pass's test says nothing about this pass's");
    const auto counter = proof.Phi(Header, false);
    const auto next = proof.Atom(Body, false);
    proof.SetEdges(counter, {{Entry, next}, {Latch, next}});
    expect(proof.Equal(counter, next, {}), false, "a counter is not its next value");
}

void testLoopValues() {
    auto proof = loopProof();
    const auto mask = proof.Phi(Header, true);
    const auto cond = proof.Atom(Body, true);
    const auto value = proof.Phi(Header, false);
    const auto computed = proof.Atom(Body, false);
    const auto stay = proof.And(mask, cond);
    const auto written = proof.Select(stay, computed, value);
    const auto initial = proof.Atom(Entry, false);
    proof.SetEdges(mask, {{Entry, LaneProof::True}, {Latch, stay}});
    proof.SetEdges(value, {{Entry, initial}, {Latch, written}});
    const Literal gone[]{{mask, false}};
    const Literal leaves[]{{stay, false}};
    expect(proof.Equal(written, value, gone), true, "a lane that left keeps its value");
    expect(proof.Equal(written, value, leaves), true, "a lane that leaves in this pass keeps its value");
    expect(proof.Equal(written, value, {}), false, "a lane that stays gets a new one");
    const auto copy = proof.Phi(Header, false);
    proof.SetEdges(copy, {{Entry, initial}, {Latch, proof.Select(stay, computed, copy)}});
    expect(proof.Equal(copy, value, {}), true, "two loop values that change together");
    const auto merged = proof.Phi(Merge, false);
    proof.SetEdges(merged, {{Header, value}});
    expect(proof.Equal(merged, value, {}), true, "a value carried out of the loop");
}

void testNestedLoop() {
    LaneProof proof({0u, 0u, 1u, 2u, 3u, 3u, 5u});
    const auto outer = proof.Phi(1u, true);
    const auto enter = proof.And(outer, proof.Atom(2u, true));
    const auto inner = proof.Phi(3u, true);
    const auto value = proof.Phi(1u, false);
    const auto inside = proof.Phi(3u, false);
    const auto innerBack = proof.And(inner, proof.Atom(4u, true));
    const auto innerValue = proof.Select(innerBack, proof.Atom(4u, false), inside);
    const auto outerBack = proof.And(enter, proof.Atom(5u, true));
    proof.SetEdges(outer, {{0u, LaneProof::True}, {6u, outerBack}});
    proof.SetEdges(inner, {{2u, enter}, {4u, innerBack}});
    proof.SetEdges(inside, {{2u, value}, {4u, innerValue}});
    proof.SetEdges(value, {{0u, proof.Atom(0u, false)}, {6u, inside}});
    expect(proof.Implies(inner, outer), true, "the inner mask implies the outer one");
    const Literal gone[]{{outer, false}};
    expect(proof.Equal(inside, value, gone), true, "an inner loop does not touch a lane that left the outer one");
    const Literal skipped[]{{enter, false}};
    expect(proof.Equal(inside, value, skipped), true, "nor a lane that skipped it");
    expect(proof.Equal(inside, value, {}), false, "it does touch the others");
}

void testLemma() {
    auto proof = loopProof();
    const auto mask = proof.Phi(Header, true);
    const auto back = proof.Atom(Body, true);
    proof.SetEdges(mask, {{Entry, LaneProof::True}, {Latch, back}});
    expect(proof.Implies(back, mask), false, "nothing says a lane may not come back");
    proof.SetLemma(std::pair{back, mask});
    expect(proof.Implies(back, mask), true, "a proven fact is used");
    expect(proof.Implies(proof.And(back, proof.Atom(Body, true)), mask), true, "also inside a conjunction");
    proof.SetLemma(std::nullopt);
    expect(proof.Implies(back, mask), false, "and dropped again");
}

void testComparisons() {
    LaneProof proof({0u});
    const auto a = proof.Atom(0u, true);
    const auto x = proof.Atom(0u, false);
    const auto y = proof.Atom(0u, false);
    const auto below = proof.Test(1u, {x, y});
    expect(below == proof.Test(1u, {x, y}), true, "the same comparison is one node");
    expect(below == proof.Test(2u, {x, y}), false, "another comparison is not");
    expect(below == proof.Test(1u, {y, x}), false, "nor is the turned one");
    const auto guarded = proof.Test(1u, {proof.Select(a, x, y), y});
    const Literal active[]{{a, true}};
    const Literal inactive[]{{a, false}};
    expect(proof.Equal(guarded, below, active), true, "a comparison of a value known under the guard");
    expect(proof.Equal(guarded, below, inactive), false, "not without the guard");
    expect(proof.Implies(proof.And(a, guarded), below), true, "a comparison follows the chosen operand");
}

void testFrozenComparison() {
    auto proof = loopProof();
    const auto alive = proof.Phi(Header, true);
    const auto counter = proof.Phi(Header, false);
    const auto stepped = proof.Atom(Body, false);
    const auto limit = proof.Atom(Entry, false);
    const auto kept = proof.Select(alive, stepped, counter);
    const auto runs = proof.Test(1u, {kept, limit});
    proof.SetEdges(alive, {{Entry, LaneProof::True}, {Latch, proof.And(alive, runs)}});
    proof.SetEdges(counter, {{Entry, limit}, {Latch, kept}});
    const Literal finished[]{{alive, false}};
    expect(proof.Equal(kept, counter, finished), true, "a finished lane keeps its counter");
    expect(proof.Equal(runs, proof.Test(1u, {counter, limit}), finished), true, "and the comparison of it");
    expect(proof.Equal(kept, counter, {}), false, "a running lane does not");
}

void testSharedValues() {
    LaneProof proof({0u});
    const auto lane = proof.Atom(0u, true);
    const auto light = proof.Atom(0u, false, true);
    const auto zero = proof.Atom(LaneProof::NoBlock, false, true);
    const auto own = proof.Atom(0u, false);
    const auto lit = proof.Test(1u, {light, zero});
    const auto near = proof.Test(1u, {own, zero});
    const auto contains = [](const std::vector<Literal>& parts, Node node, bool value) { return std::ranges::find(parts, Literal{node, value}) != parts.end(); };
    const auto both = proof.UniformParts(proof.And(lane, lit));
    expect(both.size() == 1u && contains(both, lit, true), true, "a shared condition of the branch holds for every lane");
    expect(proof.UniformParts(proof.And(lane, near)).empty(), true, "a condition of the lane's own value does not");
    expect(proof.UniformParts(proof.Or(lane, lit)).empty(), true, "nor does one that another lane need not meet");
    expect(contains(proof.UniformParts(proof.And(lane, proof.Not(lit))), lit, false), true, "a shared condition that fails");
    const auto phi = proof.Phi(0u, true, true);
    expect(contains(proof.UniformParts(proof.And(lane, phi)), phi, true), true, "a shared value of the control flow");
    expect(proof.UniformParts(proof.And(lane, proof.Phi(0u, true))).empty(), true, "a lane's value of the control flow");
}

void testParts() {
    auto proof = loopProof();
    const auto a = proof.Atom(Entry, true);
    const auto b = proof.Atom(Entry, true);
    const auto x = proof.Atom(Entry, false);
    const auto parts = proof.BooleanParts(proof.And(a, proof.Not(b)));
    expect(std::ranges::find(parts, a) != parts.end() && std::ranges::find(parts, b) != parts.end(), true, "the parts of a mask");
    const auto value = proof.Phi(Header, false);
    const auto inner = proof.Phi(Merge, false);
    proof.SetEdges(value, {{Entry, x}, {Latch, value}});
    proof.SetEdges(inner, {{Body, proof.Select(a, value, x)}});
    expect(proof.Mentions(inner, x, Header), true, "a value reaches through a later block");
    expect(proof.Mentions(inner, value, Header), true, "up to the loop's own value");
    expect(proof.Mentions(value, x, Header), false, "but not into the previous pass");
}

}

int main() {
    testPropositions();
    testLoopMask();
    testClaimsAreNotReusedAfterFailing();
    testValuesOfOtherPasses();
    testLoopValues();
    testNestedLoop();
    testLemma();
    testComparisons();
    testFrozenComparison();
    testSharedValues();
    testParts();
    if (failures != 0) return EXIT_FAILURE;
    std::puts("lane proof tests passed");
    return EXIT_SUCCESS;
}
