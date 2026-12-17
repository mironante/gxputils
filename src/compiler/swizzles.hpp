#pragma once
#include <glslang/MachineIndependent/localintermediate.h>
#include <string_view>

namespace gxpu {
using namespace glslang;

// Glslang's SPIR-V visitor doesn't implement EOpMatrixSwizzle. In its HLSL
// representation each source row is a column, followed by vector selectors.
struct CgSelectors final : TIntermTraverser {
    const char *error = nullptr;

    // Automatic Vulkan bindings do not account for explicit Cg TEXUNITs.
    void visitSymbol(TIntermSymbol *symbol) override {
        auto &q = symbol->getQualifier();
        if (symbol->getBasicType() != EbtSampler || !q.semanticName) return;
        std::string_view semantic(q.semanticName);
        if (semantic.substr(0, 7) != "TEXUNIT") return;
        semantic.remove_prefix(7);
        unsigned unit = 0;
        for (char c : semantic) {
            if (c < '0' || c > '9' || (unit = 10 * unit + (c - '0')) >= 16) {
                error = "invalid sampler TEXUNIT";
                return;
            }
        }
        q.layoutBinding = unit;
    }

    bool visitBinary(TVisit, TIntermBinary *node) override {
        if (node->getOp() != EOpMatrixSwizzle) return true;
        auto *selectors = node->getRight()->getAsAggregate();
        if (!selectors || selectors->getSequence().empty() || selectors->getSequence().size() % 2) {
            error = "invalid matrix selectors";
            return false;
        }
        auto &indices = selectors->getSequence();
        auto index = [&](size_t i) {
            return indices[i]->getAsConstantUnion()->getConstArray()[0].getIConst();
        };
        for (size_t i = 2; i < indices.size(); i += 2)
            if (index(i) != index(0)) {
                error = "unsupported multi-row matrix swizzle";
                return false;
            }

        auto *row = new TIntermBinary(EOpIndexDirect);
        row->setLeft(node->getLeft());
        row->setRight(indices.front()->getAsTyped());
        row->setType(TType(row->getLeft()->getType(), 0));
        node->setLeft(row);
        node->setOp(EOpVectorSwizzle);
        for (size_t i = 0; i < indices.size() / 2; ++i)
            indices[i] = indices[2 * i + 1];
        indices.resize(indices.size() / 2);
        return true;
    }
};
}
