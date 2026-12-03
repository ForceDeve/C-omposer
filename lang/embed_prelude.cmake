# Turns lib/prelude.cm7 into a C string (cm7_prelude_text) at build time.
file(READ "${IN}" content)
string(REPLACE "\\" "\\\\" content "${content}")
string(REPLACE "\"" "\\\"" content "${content}")
string(REPLACE "\n" "\\n\"\n\"" content "${content}")
file(WRITE "${OUT}" "/* generated from lib/prelude.cm7 */\nconst char cm7_prelude_text[] =\n\"${content}\";\n")
