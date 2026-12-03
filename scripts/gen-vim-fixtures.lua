-- From the repository root: nvim --headless -u NONE -i NONE -n -l scripts/gen-vim-fixtures.lua
local version = vim.version()
assert(version.major == 0 and version.minor == 11 and version.patch == 5, "requires Neovim 0.11.5")
-- Initial text, keys, initial byte column on line one. Each case starts in Normal mode.
local cases = {
  {"", "ihello<Esc>"}, {"abc", "a!<Esc>"}, {"", "ihello world<Esc>u"},
  {"one two three four", "3dw"}, {"one two three four", "3dw|u"},
  {"abc def", "ciwhello<Esc>w."}, {"abc def", "ciwhello<Esc>|w.|u"},
  {"a b", "ciwlong word<Esc>u<C-r>"}, {"one\ntwo", "yyp"},
  {"one\ntwo", "Gdd"}, {"a!  bc.", "wwe"}, {"ab\n\nx", "ljjkk"},
  {"abc", "3x"}, {"abc", "$x"}, {"abc def", "daw"}, {"abc def", "wdiw"},
  {"éx🙂", "lx"}, {"a\nb\n", "gg"}, {"abc", "lvhd"}, {"a\nb\nc", "Vjd"},
  {"a\nb\nc", "2G"}, {"abc", "$"}, {"one two one", "/one<CR>n"},
  {"abcdefghij", "2x3."}, {"ab", "3iX<Esc>"}, {"one two three four five six seven", "2d3w"},
  {"a b c", "vlld."}, {"a b c", "viwcxy<Esc>w."}, {"first\n", "Gdd"},
  {"abcd\n1234\nwxyz", "l<C-v>jly"}, {"abcd\n1234\nwxyz", "l<C-v>jld"},
  {"abcd\n1234\nwxyz", "l<C-v>jlcQ<Esc>"}, {"abcd\n1234\nwxyz", "l<C-v>jlcQ<Esc>|u"},
  {"abcd\n1234\nwxyz", "l<C-v>jlyG0p"}, {"abcde\nX\nfghij", "2l<C-v>2jld"},
  {"abcde\nX\nfghij", "2l<C-v>2jlI#<Esc>"}, {"abcde\nX\nfghij", "2l<C-v>2jlA!<Esc>"},
  {"abcde\n\tXYZ\nfghij", "l<C-v>2jld"}, {"abcde\n\tXYZ\nfghij", "l<C-v>2jlc!<Esc>"},
  {"one\n\ntwo", "w"}, {"one\n\ntwo", "ww"}, {"abc", "vll"}, {"abc", "vhh", 2},
  -- Substitute (Vim roadmap, milestone 5): the acceptance table, then the edges.
  {"aa aa\naa", ":s/aa/bb/<CR>"}, {"aa aa\naa", ":s/aa/bb/g<CR>"},
  {"aa aa\naa", ":%s/aa/bb/<CR>"}, {"aa aa\naa", ":%s/aa/bb/g<CR>"},
  {"int main(int argc)", ":%s/int/void/g<CR>"}, {"aa aa\naa", "j:s/aa/bb/<CR>"},
  {"x\n  aa aa\n  aa", ":%s/aa/bb/g<CR>"}, {"x\n  aa aa\n  aa", ":%s/aa/bb/g<CR>|u"},
  {"x\n  aa aa\n  aa", ":%s/aa/bb/g<CR>|u|<C-r>"}, {"aa aa", ":s/aa//g<CR>"},
  {"a/b a/b", ":s/a\\/b/c\\/d/g<CR>"}, {"aa aa\naa", ":%s/aa/[&]/g<CR>"},
  {"aa", ":s/aa/b\\&c<CR>"}, {"aa aa", ":s#aa#b<CR>"}, {"aa aa\naa", ":%s/aa/b/gg<CR>"},
  {"aa aa\nAA", ":%s/aa/x/gi<CR>"}, {"one aa aa", "/aa<CR>:%s//X/<CR>"},
  {"aa aa\nbb aa", ":%s/aa/bb/g<CR>gg0n"}, {"éa éa\naé", ":%s/é/E/g<CR>"},
  {"aa aa", ":%s/zz/X/g<CR>"}, {"ab ab", ":%s/ab/abab/g<CR>"},
  -- Bracket and quote text objects (milestone 7).
  {"f(a, (b), c)", "di(", 6}, {"f(a, (b), c)", "di(", 3}, {"f(a, (b), c)", "da(", 6},
  {"f(a, (b), c)", "2di(", 6}, {"f(a, (b), c)", "di(", 1}, {"f(a, (b), c)", "di(", 11},
  {"f(a, (b), c)", "di(", 0}, {"x = f(a)", "di(", 0}, {"f()", "ci(X<Esc>", 1}, {"f()", "di(", 1},
  {"f(a) x", "di(", 5}, {"(a\nb)", "di(", 1}, {"a[1][2]", "di[", 2}, {"<a b>", "di<", 2},
  {"{a}", "diB", 1}, {"(a)", "dib", 1}, {"f(a, b)", "ci)xy<Esc>", 3}, {"f(a, b)", "yi(", 4},
  {"if (x) {\n    foo;\n    bar;\n}", "jdi{"}, {"if (x) {\n    foo;\n    bar;\n}", "jci{X<Esc>"},
  {"if (x) {\n    foo;\n    bar;\n}", "jda{"}, {"if (x) {\n    foo;\n}", "jyi{"},
  {"f(a) g(b)", "ci(x<Esc>|ww.", 2}, {"    foo\nbar", "ccX<Esc>"},
  {'say "hi there" now', 'di"', 6}, {'say "hi there" now', 'da"', 6}, {'say "hi there"', 'da"', 6},
  {'say "hi" "yo"', 'di"', 0}, {'say "hi" "yo"', 'di"', 8}, {'say "hi" "yo"', 'di"', 7},
  {'say "a\\"b" x', 'di"', 5}, {"it's 'x'", "di'", 6}, {"a `b` c", "ci`Z<Esc>", 3},
  {'x ""', 'ci"Q<Esc>'}, {'"', 'di"'}, {"f(a, b)", "vi(", 3}, {"f(a, b)", "va(", 3}, {'x "q"', 'vi"'},
  -- Everyday Normal-mode editing (milestone 7).
  {"  abc", "IX<Esc>", 4}, {"abc", "AX<Esc>"}, {"ab", "3IX<Esc>"}, {"ab\ncd", "AX<Esc>|j."},
  {"  ab\ncd", "oX<Esc>"}, {"  ab\ncd", "OX<Esc>"}, {"  ab", "o<Esc>"}, {"ab", "3oX<Esc>"},
  {"ab\ncd", "oX<Esc>|j."}, {"ab", "OX<Esc>u"}, {"a\nb", "Go<Esc>"},
  {"abc", "lylP"}, {"abc", "lyl3P"}, {"a\nb", "jyykP"}, {"a\nb", "yyjP"},
  {"abcd", "rX"}, {"abcd", "l2rX"}, {"abcd", "l9rX"}, {"abcd", "rX|ll."},
  {"a\n  b\nc", "J"}, {"a\nb\nc", "3J"}, {"a \nb", "J"}, {"a\n)b", "J"}, {"a\n\nb", "J"}, {"a", "J"},
  {"a\nb\nc\nd", "J|j."}, {"ab\n  cd", "J|u"},
  {"abc def", "wD", 0}, {"abc def\nxy\nz", "l2D"}, {"abc def", "lCX<Esc>"}, {"abc def\nxyz", "lC<Esc>|j."},
  {"abc", "lX"}, {"abc", "sZ<Esc>"}, {"  abc\nd", "SZ<Esc>"}, {"ab\ncd", "Yjp"},
  {"a,b,c,d", "f,"}, {"a,b,c,d", "2f,"}, {"a,b,c,d", "f,;"}, {"a,b,c,d", "f,;,"}, {"a,b,c,d", "$F,"},
  {"a,b,c,d", "t,"}, {"a,b,c,d", "t,;"}, {"a,b,c,d", "$T,;"}, {"a,b,c,d", "df,"}, {"a,b,c,d", "dt,"},
  {"a,b,c,d", "$dF,"}, {"a,b,c,d", "$dT,"}, {"a,b,c,d", "fz"}, {"a,b,c,d", "f,d;"}, {"a,b,c,d", "vf,;d"},
  {"a,b\nc,d", "jf,|k;"}, {"a,b,c,d", "ct,X<Esc>|.", 0},
  {"foo bar foo foobar foo", "*"}, {"foo bar foo foobar foo", "**"}, {"foo bar foo", "#"},
  {"foo bar foo foobar foo", "g*"}, {"  foo x foo", "*"}, {"foo.bar foo", "*n"}, {"foo bar foo", "*N"},
  {"one two one two", "$?one<CR>"}, {"one two one two", "$?one<CR>n"}, {"one two one two", "$?one<CR>N"},
  {"foo x foo y foo", "*:s//Z/g<CR>"},
  -- Regular expressions, ranges and confirmation (milestone 6). <Bar> is `|`.
  {"abc", ":s/x*/-/g<CR>"}, {"abc", ":s/b*/-/g<CR>"}, {"aaa", ":s/a\\=/x/g<CR>"},
  {"a\tb", ":s/a/x\\ty/<CR>"}, {"ab", ":s/a/x\\ry/<CR>"},
  {"foo bar", ":s/\\(\\w\\+\\) \\(\\w\\+\\)/\\2 \\1/<CR>"}, {"foo bar", ":s/\\v(\\w+) (\\w+)/\\u\\2 \\U\\1/<CR>"},
  {"foo bar", ":s/o\\{-1,}/0/g<CR>"}, {"foo bar", ":s/fo\\zso/0/<CR>"}, {"foo bar", ":s/f\\zeoo/F/<CR>"},
  {"Foo foo", ":s/\\cfoo/x/g<CR>"}, {"a1b22c", ":s/\\d\\+/#/g<CR>"}, {"x.y", ":s/\\V./!/<CR>"},
  {"abab", ":s/\\(ab\\)*/X/<CR>"}, {"aXbXc", ":s/[A-Z]/_/g<CR>"}, {"abc", ":s/[^b]/_/g<CR>"},
  {"a.b", ":s/a.b/X/<CR>"}, {"a b", ":s/a\\<Bar>b/X/g<CR>"}, {"a b", ":s/\\va<Bar>b/X/g<CR>"},
  {"ab", ":s/^/>/<CR>"}, {"ab", ":s/$/</<CR>"}, {"ab", ":s/b$/</<CR>"}, {"a^b$c", ":s/^a^b$c$/ok/<CR>"},
  {"hello", ":s/l\\+/L/<CR>"}, {"hello", ":s/\\%(l\\)\\{2}/L/<CR>"}, {"aaaa", ":s/a\\{2,3}/X/g<CR>"},
  {"x [a] y", ":s/\\[a]/B/<CR>"}, {"one two", ":s/\\<t\\w*/X/<CR>"}, {"a-b", ":s/[a-]/_/g<CR>"},
  {"tab\there", ":s/\\s/_/<CR>"}, {"Ab1", ":s/[[:upper:][:digit:]]/_/g<CR>"}, {"ab", ":s/b/[&]/<CR>"},
  {"ab", ":s/b/\\&/<CR>"}, {"ab", ":s/a/x/<CR>:s/b/~y/<CR>"}, {"foo", ":s/o/<CR>"},
  {"éa éa", ":s/é./X/g<CR>"}, {"foo foobar", "/foo\\><CR>"}, {"a1 b2", "/\\d<CR>n"},
  {"aa\nbb\naa\nbb\naa", ":2,4s/a/x/g<CR>"}, {"aa\nbb\naa\nbb\naa", "j:.,$s/a/x/<CR>"},
  {"aa\nbb\naa\nbb\naa", "j:.,+2s/a/x/<CR>"}, {"aa\nbb\naa\nbb\naa", ":3s/a/x/<CR>"},
  {"aa\nbb\naa\nbb\naa", "jVj:s/b/y/<CR>"}, {"aa\nbb\naa\nbb\naa", "jvj:s/a/x/<CR>"},
  {"aa\nbb\naa", "Vj<Esc>G:'<,'>s/a/x/<CR>"}, {"a\nb\nc\nd", ":3<CR>"}, {"a\n  b\nc", ":2<CR>"},
  {"a\nb\nc", ":$<CR>"}, {"a\nb\nc", "G:-1<CR>"},
  {"a a a a", ":s/a/b/gc<CR>ynyq"}, {"a a a a", ":s/a/b/gc<CR>nyq"}, {"a a a a", ":s/a/b/gc<CR>na"},
  {"a a a a", ":s/a/b/gc<CR>nl"}, {"a\na\na", ":%s/a/b/c<CR>yn<Esc>"}, {"a\na\na", ":%s/a/b/c<CR>yyy"},
  {"a a", ":s/a/b/gc<CR>yy|u"},
  -- Everyday motions and operators.
  {"a.b c-d  e", "W"}, {"a.b c-d  e", "WW"}, {"a.b c-d  e", "E"}, {"a.b c-d  e", "$B"}, {"a.b c-d  e", "$ge"},
  {"a.b c-d  e", "$gE"}, {"a.b c-d  e", "dW"}, {"a.b c-d  e", "cWx<Esc>"}, {"a.b c-d  e", "dE"}, {"ab cd", "$dge"},
  {"a\n\nb", "Gge"}, {"ab cd", "2W"},
  {"  ab", "$^"}, {"  ab\n  cd", "2_"}, {"  ab\n  cd", "d_"}, {"  ab\n cd", "jd^", 3},
  {"f(a(b)c)", "%"}, {"f(a(b)c)", "%%"}, {"f(a(b)c)", "d%", 3}, {"x [a] y", "%"}, {"x {a}", "d%"}, {"ab", "%"},
  {"a(b)", "d%"}, {"{\n  a\n}", "%"}, {"a\nb\nc\nd", "50%"},
  {"a\nb\n\nc\nd\n\ne", "}"}, {"a\nb\n\nc\nd\n\ne", "2}"}, {"a\nb\n\nc\nd\n\ne", "G{"}, {"a\nb\n\nc", "d}"},
  {"a\nb\n\nc", "jd{"}, {"a\nb", "}"}, {"a\nb", "d}"}, {"a\n\n\nb", "j}"},
  {"ab\ncd", ">>"}, {"  ab\ncd", "<<"}, {"ab\n\ncd", "3>>"}, {"ab\ncd", ">j"}, {"ab\ncd", "Vj>"}, {" ab", "<<"},
  {"\tab", ">>"}, {"ab\ncd\nef", ">>j."}, {"ab\ncd", ">k", 1, 2}, {"  ab", ">>", 3}, {"ab\ncd", ">ip"},
  {"        ab", "<<<<"}, {"ab\ncd", "Vj>."},
  {"aBc", "~"}, {"aBc", "3~"}, {"aBc", "10~"}, {"ab cd", "gUiw"}, {"AB cd", "guu"}, {"ab cd", "gUU"},
  {"aB", "g~~"}, {"ab cd", "gUw"}, {"ab cd", "vlU"}, {"AB", "vlu"}, {"aBc", "v$~"}, {"ab cd\nef gh", "guu", 3},
  {"ab cd\nef gh", "gUj", 3}, {"ab cd", "gUiw", 4}, {"ab cd", "3~", 3}, {"ab cd", "gUgU"}, {"ab cd", "gUiw|w."},
  {"x 7 y", "<C-a>"}, {"x 7 y", "5<C-a>"}, {"x 7 y", "<C-x><C-x>"}, {"x -3", "<C-a><C-a><C-a><C-a>"},
  {"a9", "<C-a>"}, {"x 0x0f", "<C-a>"}, {"abc", "<C-a>"}, {"x 1 y", "<C-a>w."}, {"a12b", "l<C-a>"},
  {"x 007", "<C-a>"}, {"x 0xFF", "<C-a>"}, {"a1 b2", "w<C-a>"},
  {"a\nb\n\nc\nd", "yip"}, {"a\nb\n\nc\nd", "dap"}, {"a\nb\n\nc\nd", "Gdap"}, {"a\nb\n\n\nc", "jjdip"},
  {"a\nb\n\nc", "vipd"}, {"a\nb\n\nc\n\nd", "d2ap"}, {"a\n\nb\nc", "jdap"}, {"a\nb\n\nc", "cipX<Esc>"},
  -- Neovim leaves 'startofline' off: line jumps and line deletes keep the column.
  {"ab\n    cd", "G"}, {"ab\n    cd", "lG"}, {"    ab\ncd", "jgg"}, {"ab\n    cd\nef", "2G"},
  {"x\n  ab\n  cd", "jldd"}, {"  ab\n  cd", "ldd"}, {"ab\ncd", "Gj"}, {"ab\ncd", "dk"},
  -- Marks, the jump back, mark ranges, :sort (milestone 8).
  {"ab\n  cd\nef", "jlmagg'a"}, {"ab\n  cd\nef", "jlmagg`a"}, {"ab\ncd\nef", "jmaGd'a"}, {"ab cd", "wmab0y`a"},
  {"ab\ncd", "jlmaggOnew<Esc>`a"}, {"ab\ncd\nef", "jmaggdd'a"}, {"ab\ncd", "lmax`a"},
  {"a\nb\nc\nd", "G''"}, {"a\nb\nc\nd", "G''''"}, {"a\nb\nc\nd", "jlG``"}, {"x a\ny\nz a", "/a<CR>``"},
  {"a\nb\nc\nd", "jmajjmb:'a,'bs/$/!/<CR>"}, {"a\nb", "'z"},
  {"c\na\nb", ":sort<CR>"}, {"c\na\nb", ":sort!<CR>"}, {"b\nA\na\nB", ":sort i<CR>"}, {"x10\nx9\ny\nx-2", ":sort n<CR>"},
  {"b\na\nb\na", ":sort u<CR>"}, {"z\nc\na\nb\nz", ":2,4sort<CR>"}, {"B\nb\na", ":sort ui<CR>"},
  {"ab\ncd", "gj"}, {"ab\ncd", "jgk"},
}
local function offset(pos, lines)
  local byte = pos[2]
  for row = 1, pos[1] - 1 do byte = byte + #lines[row] + 1 end
  return byte
end
local rows = {}
for _, c in ipairs(cases) do
  vim.cmd("enew!")
  vim.bo.tabstop = 4
  -- The editor's default indent: four spaces.
  vim.bo.shiftwidth = 4
  vim.bo.expandtab = true
  vim.api.nvim_buf_set_lines(0, 0, -1, true, vim.split(c[1], "\n", {plain=true}))
  vim.api.nvim_win_set_cursor(0, {1, c[3] or 0})
  vim.fn.setreg('"', {})
  for _, sequence in ipairs(vim.split(c[2], "|", {plain=true})) do
    vim.cmd("let &ul = &ul")
    vim.api.nvim_feedkeys(vim.api.nvim_replace_termcodes(sequence, true, false, true), "nx", false)
  end
  local lines = vim.api.nvim_buf_get_lines(0, 0, -1, true)
  local mode = vim.api.nvim_get_mode().mode
  local anchor = -1
  if mode == 'v' or mode == 'V' then
    local pos = vim.fn.getpos('v')
    anchor = offset({pos[2], pos[3]-1}, lines)
  end
  -- Arrays keep the checked-in JSON deterministic and put one reference case on a line.
  table.insert(rows, vim.json.encode({c[1], (c[2]:gsub("|","")), c[3] or 0, table.concat(lines, "\n"),
      offset(vim.api.nvim_win_get_cursor(0), lines), mode, anchor, vim.fn.getreg('"'), vim.fn.getregtype('"')}))
  vim.api.nvim_feedkeys(vim.api.nvim_replace_termcodes("<Esc>", true, false, true), "nx", false)
end
local file = assert(io.open("Tests/LavaTextTests/Fixtures/vim-0.11.5.json","w"))
file:write("[\n",table.concat(rows,",\n"),"\n]\n")
file:close()
