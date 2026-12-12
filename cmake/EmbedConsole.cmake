# Keep the installed front self-contained. Byte arrays preserve the UTF-8 source
# exactly and avoid C99 string literal length and escaping issues.
function(embed_asset filename symbol)
  file(READ "${INPUT_DIR}/${filename}" hex HEX)
  string(REPEAT ".." 16 row)
  string(REGEX REPLACE "(${row})" "\\1\n" hex "${hex}")
  string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
  file(APPEND "${OUTPUT}" "static const unsigned char ${symbol}[] = {\n${bytes}\n};\n")
endfunction()

file(WRITE "${OUTPUT}" "/* Generated from src/app/console. */\n")
embed_asset(index.html console_html)
embed_asset(console.css console_css)
embed_asset(console.js console_js)
