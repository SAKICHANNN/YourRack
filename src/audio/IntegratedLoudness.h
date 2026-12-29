#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <utility>

namespace aura
{
// Stores the unquantised energies of complete, overlapping 400 ms blocks.
// All methods belong to one audio owner. prepare/release/destruction are
// quiescent operations; addBlock/reset/readback neither allocate nor free.
class IntegratedLoudness
{
public:
    static constexpr size_t defaultCapacity = 144000;

    IntegratedLoudness() noexcept = default;
    IntegratedLoudness(const IntegratedLoudness&) = delete;
    IntegratedLoudness& operator=(const IntegratedLoudness&) = delete;

    bool prepare(size_t capacity = defaultCapacity) noexcept
    {
        release();
        if (capacity == 0 || capacity > defaultCapacity)
            return false;

        // The pool is deliberately not value-initialised: reset only discards
        // the tree, and each subsequently acquired node is fully overwritten.
        std::unique_ptr<Node[]> next(new (std::nothrow) Node[capacity + 1]);
        if (!next)
            return false;

        nodes = std::move(next);
        poolCapacity = static_cast<uint32_t>(capacity);
        absoluteGate = std::pow(10.0, (-70.0 - loudnessOffset) / 10.0);
        reset();
        return true;
    }

    void release() noexcept
    {
        nodes.reset();
        poolCapacity = 0;
        reset();
    }

    void reset() noexcept
    {
        root = 0;
        usedNodes = 0;
        blockCount = 0;
        totalEnergy = 0.0;
        integrated = negativeInfinity();
        invalid = false;
        capacityExceeded = false;
    }

    void addBlock(double stereoMeanEnergy) noexcept
    {
        if (!prepared() || invalid)
            return;
        if (!std::isfinite(stereoMeanEnergy) || stereoMeanEnergy < 0.0)
        {
            invalidate();
            return;
        }
        if (stereoMeanEnergy < absoluteGate)
            return;
        if (blockCount >= poolCapacity)
        {
            capacityExceeded = true;
            invalidate();
            return;
        }
        if (blockCount == std::numeric_limits<uint64_t>::max())
        {
            invalidate();
            return;
        }

        const double nextEnergy = totalEnergy + stereoMeanEnergy;
        if (!std::isfinite(nextEnergy))
        {
            invalidate();
            return;
        }

        root = insert(root, stereoMeanEnergy, 0);
        ++blockCount;
        totalEnergy = nextEnergy;
        if (invalid)
            return;

        // Recompute the relative gate over every absolute-gated block. The
        // suffix then supplies its exact membership, without histogram bins.
        const double relativeGate = (totalEnergy / static_cast<double>(blockCount)) * 0.1;
        const double threshold = relativeGate > absoluteGate ? relativeGate : absoluteGate;
        uint64_t gatedCount = 0;
        double gatedEnergy = 0.0;
        uint32_t index = root;
        unsigned depth = 0;
        while (index != 0)
        {
            if (++depth > maximumDepth)
            {
                invalidate();
                return;
            }
            const Node& node = nodes[index];
            if (node.energy < threshold)
            {
                index = node.right;
            }
            else
            {
                gatedCount += node.multiplicity;
                gatedCount += count(node.right);
                gatedEnergy += node.energy * static_cast<double>(node.multiplicity);
                gatedEnergy += sum(node.right);
                if (!std::isfinite(gatedEnergy)
                    || gatedCount > blockCount)
                {
                    invalidate();
                    return;
                }
                index = node.left;
            }
        }
        if (gatedCount == 0 || !(gatedEnergy > 0.0))
        {
            invalidate();
            return;
        }

        integrated = loudnessOffset
            + 10.0 * std::log10(gatedEnergy / static_cast<double>(gatedCount));
        if (!std::isfinite(integrated))
            invalidate();
    }

    void invalidate() noexcept
    {
        if (prepared())
        {
            invalid = true;
            integrated = std::numeric_limits<double>::quiet_NaN();
        }
    }

    bool prepared() const noexcept { return nodes != nullptr; }
    bool valid() const noexcept { return prepared() && !invalid; }
    bool full() const noexcept { return capacityExceeded; }
    double loudness() const noexcept { return integrated; }
    uint64_t acceptedBlocks() const noexcept { return blockCount; }

private:
    struct Node
    {
        double energy;
        double subtreeEnergy;
        uint32_t left;
        uint32_t right;
        uint32_t multiplicity;
        uint32_t subtreeCount;
        uint8_t height;
    };

    static constexpr double loudnessOffset = -0.691;
    // An AVL containing at most 144000 nodes needs fewer than 26 levels.
    // Keep an independent defensive bound on recursion and suffix traversal.
    static constexpr unsigned maximumDepth = 32;

    static double negativeInfinity() noexcept
    {
        return -std::numeric_limits<double>::infinity();
    }

    unsigned height(uint32_t index) const noexcept
    {
        return index == 0 ? 0u : nodes[index].height;
    }

    uint32_t count(uint32_t index) const noexcept
    {
        return index == 0 ? 0u : nodes[index].subtreeCount;
    }

    double sum(uint32_t index) const noexcept
    {
        return index == 0 ? 0.0 : nodes[index].subtreeEnergy;
    }

    void update(uint32_t index) noexcept
    {
        Node& node = nodes[index];
        const unsigned leftHeight = height(node.left);
        const unsigned rightHeight = height(node.right);
        const unsigned nextHeight = 1u + (leftHeight > rightHeight ? leftHeight : rightHeight);
        const uint64_t nextCount = static_cast<uint64_t>(count(node.left))
            + node.multiplicity + count(node.right);
        const double nextSum = sum(node.left)
            + node.energy * static_cast<double>(node.multiplicity) + sum(node.right);
        if (nextHeight > maximumDepth || nextCount > poolCapacity
            || nextCount > std::numeric_limits<uint32_t>::max()
            || !std::isfinite(nextSum))
        {
            invalidate();
            return;
        }
        node.height = static_cast<uint8_t>(nextHeight);
        node.subtreeCount = static_cast<uint32_t>(nextCount);
        node.subtreeEnergy = nextSum;
    }

    uint32_t rotateLeft(uint32_t index) noexcept
    {
        const uint32_t pivot = nodes[index].right;
        nodes[index].right = nodes[pivot].left;
        nodes[pivot].left = index;
        update(index);
        update(pivot);
        return pivot;
    }

    uint32_t rotateRight(uint32_t index) noexcept
    {
        const uint32_t pivot = nodes[index].left;
        nodes[index].left = nodes[pivot].right;
        nodes[pivot].right = index;
        update(index);
        update(pivot);
        return pivot;
    }

    uint32_t insert(uint32_t index, double energy, unsigned depth) noexcept
    {
        if (depth >= maximumDepth)
        {
            invalidate();
            return index;
        }
        if (index == 0)
        {
            if (usedNodes >= poolCapacity)
            {
                invalidate();
                return 0;
            }
            const uint32_t acquired = ++usedNodes;
            nodes[acquired] = Node { energy, energy, 0, 0, 1, 1, 1 };
            return acquired;
        }

        Node& node = nodes[index];
        if (energy < node.energy)
            node.left = insert(node.left, energy, depth + 1);
        else if (energy > node.energy)
            node.right = insert(node.right, energy, depth + 1);
        else
        {
            if (node.multiplicity == std::numeric_limits<uint32_t>::max())
            {
                invalidate();
                return index;
            }
            ++node.multiplicity;
        }
        if (invalid)
            return index;
        update(index);
        if (invalid)
            return index;

        const int balance = static_cast<int>(height(node.left))
            - static_cast<int>(height(node.right));
        if (balance > 1)
        {
            if (energy > nodes[node.left].energy)
                node.left = rotateLeft(node.left);
            return rotateRight(index);
        }
        if (balance < -1)
        {
            if (energy < nodes[node.right].energy)
                node.right = rotateRight(node.right);
            return rotateLeft(index);
        }
        return index;
    }

    std::unique_ptr<Node[]> nodes;
    uint32_t poolCapacity = 0;
    uint32_t root = 0;
    uint32_t usedNodes = 0;
    uint64_t blockCount = 0;
    double absoluteGate = 0.0;
    double totalEnergy = 0.0;
    double integrated = negativeInfinity();
    bool invalid = false;
    bool capacityExceeded = false;
};
}
