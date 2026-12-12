# Turn a file into a C source defining `const char SYMBOL[]` (NUL-terminated) and
# `const unsigned long SYMBOL_len`. Usage: cmake -DINPUT=.. -DOUTPUT=.. -DSYMBOL=.. -P embed.cmake
file(READ "${INPUT}" hex HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," hex "${hex}")
string(REGEX REPLACE "(0x[0-9a-f][0-9a-f],){32}" "\\0\n" hex "${hex}")
file(WRITE "${OUTPUT}" "/* generated from ${INPUT} */\nconst char ${SYMBOL}[] = {\n${hex}0x00};\nconst unsigned long ${SYMBOL}_len = sizeof(${SYMBOL}) - 1;\n")
