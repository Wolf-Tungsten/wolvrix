#pragma once

#include <ostream>

namespace wolvrix::lib::emit
{
    inline void emitGrhSimCompilerCompatibilityMakefile(std::ostream &out, bool keepX86MemoryCmov = false)
    {
        if (!keepX86MemoryCmov)
        {
            out << "# Preserve compiler optimization defaults; no automatic workaround flags.\n";
            out << "GRHSIM_COMPILER_FLAGS :=\n";
            return;
        }

        // A cross compiler can have the x86 LLVM backend installed while targeting another architecture.
        out << R"(ifeq ($(origin GRHSIM_COMPILER_FLAGS),undefined)
ifeq ($(filter -x86-cmov-converter-force-mem-operand%,$(CPPFLAGS) $(CXXFLAGS)),)
grhsim_cmov_flags := -mllvm -x86-cmov-converter-force-mem-operand=false
GRHSIM_COMPILER_FLAGS := $(shell printf '%s\n' \
    '#if !defined(__clang__) || !(defined(__x86_64__) || defined(__i386__))' '#error unsupported target' '#endif' | \
    $(CXX) $(CPPFLAGS) $(CXXFLAGS) $(grhsim_cmov_flags) -x c++ -c - -o /dev/null >/dev/null 2>&1 && echo $(grhsim_cmov_flags))
endif
endif
)";
    }
}
