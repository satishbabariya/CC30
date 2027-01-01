# Turns the text file IN into a C++ source OUT that defines kPreludeSource.
file(READ ${IN} HEX_TEXT HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "char(0x\\1)," BYTES "${HEX_TEXT}")
file(WRITE ${OUT} "namespace c30 {\nextern const char kPreludeSource[] = {${BYTES}0};\n}\n")
