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
