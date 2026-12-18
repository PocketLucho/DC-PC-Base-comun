# Extracts the mode-switching helpers of Flycast's ARM core (core/hw/arm7/arm7.cpp) for the
# reference side of the fuzzer.
import re, sys
src = open(sys.argv[1]).read()
out = []
for name in ["static void CPUSwitchMode(int mode, bool saveState)", "void CPUUpdateCPSR()", "static void CPUUpdateFlags()",
             "static void CPUSoftwareInterrupt(int comment)", "static void CPUUndefinedException()", "void CPUFiq()", "void update_armintc()"]:
    i = src.index(name + "\n{")
    depth = 0; j = src.index("{", i)
    k = j
    while True:
        if src[k] == "{": depth += 1
        elif src[k] == "}":
            depth -= 1
            if depth == 0: break
        k += 1
    out.append(src[i:k+1])
open(sys.argv[2], "w").write("\n\n".join(out) + "\n")
