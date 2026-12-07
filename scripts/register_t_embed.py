"""Registers the T-Embed CC1101 board in main/Kconfig.projbuild and main/CMakeLists.txt.
Copies the LILYGO T-Circle-S3 entries and renames them. Idempotent: removes old T-Embed entries first."""
import re, sys, os

OLD_K, NEW_K = "BOARD_TYPE_LILYGO_T_CIRCLE_S3", "BOARD_TYPE_LILYGO_T_EMBED_CC1101"
OLD_D, NEW_D = "lilygo-t-circle-s3", "lilygo-t-embed-cc1101"

def load(p):
    t = open(p, encoding="utf-8", newline="").read()
    nl = "\r\n" if "\r\n" in t else "\n"
    return t.split(nl), nl

def save(p, L, nl):
    open(p, "w", encoding="utf-8", newline="").write(nl.join(L))

def kconfig_end(L, i):
    indent = len(L[i]) - len(L[i].lstrip())
    j = i + 1
    while j < len(L):
        s, ind = L[j].strip(), len(L[j]) - len(L[j].lstrip())
        if s.startswith(("config ", "endchoice", "endmenu", "choice", "menu ")) and ind <= indent:
            break
        j += 1
    return j

def cmake_end(L, i):
    j = i + 1
    while j < len(L) and not L[j].strip().startswith(("elseif(", "else(", "else()", "endif(", "endif()")):
        j += 1
    return j

# ---------- Kconfig
p = os.path.join("main", "Kconfig.projbuild")
L, nl = load(p)
while True:  # drop old entries
    i = next((n for n, x in enumerate(L) if x.strip() == "config " + NEW_K), None)
    if i is None:
        break
    del L[i:kconfig_end(L, i)]
i = next((n for n, x in enumerate(L) if x.strip() == "config " + OLD_K), None)
if i is None:
    sys.exit("Kconfig: T-Circle-S3 entry not found")
j = kconfig_end(L, i)
block = [x.replace(OLD_K, NEW_K) for x in L[i:j]]
block = [re.sub(r'(bool\s+)"[^"]*"', r'\1"LILYGO T-Embed CC1101"', x) if x.strip().startswith("bool") else x for x in block]
if block and block[-1].strip() != "":
    block.append("")
L[j:j] = block
save(p, L, nl)

# ---------- CMakeLists.txt
p = os.path.join("main", "CMakeLists.txt")
L, nl = load(p)
while True:
    i = next((n for n, x in enumerate(L) if "CONFIG_" + NEW_K in x and x.strip().startswith(("if(", "elseif("))), None)
    if i is None:
        break
    del L[i:cmake_end(L, i)]
i = next((n for n, x in enumerate(L) if "CONFIG_" + OLD_K in x and x.strip().startswith(("if(", "elseif("))), None)
if i is None:
    sys.exit("CMake: T-Circle-S3 entry not found")
j = cmake_end(L, i)
block = [x.replace(OLD_K, NEW_K) for x in L[i:j]]
block[0] = re.sub(r"^(\s*)if\(", r"\1elseif(", block[0])
# point BOARD_DIR at our board folder (main/boards/lilygo/t-embed-cc1101), whatever format the old entry used
BOARD_DIR_NEW = "lilygo/t-embed-cc1101"
done = False
for n, x in enumerate(block):
    if re.search(r"set\(\s*BOARD_DIR\b", x):
        block[n] = re.sub(r'set\(\s*BOARD_DIR\s+"[^"]*"\s*\)', 'set(BOARD_DIR "' + BOARD_DIR_NEW + '")', x)
        done = True
if not done:
    block.insert(1, '    set(BOARD_DIR "' + BOARD_DIR_NEW + '")')
L[j:j] = block
save(p, L, nl)

if not os.path.isfile(os.path.join("main", "boards", "lilygo", "t-embed-cc1101", "config.h")):
    sys.exit("board folder main/boards/lilygo/t-embed-cc1101 not found")
txt = nl.join(L)
if txt.count("CONFIG_" + NEW_K + ")") != 1 or txt.count('set(BOARD_DIR "' + BOARD_DIR_NEW + '")') != 1:
    print("---- debug: block written ----")
    print("\n".join(block))
    sys.exit("CMake: unexpected result")
print("T-Embed CC1101 registered")
