-- Pocket Calc: touch the keys, type on the keyboard, or roll and click.
-- It only redraws what changed, so it uses next to no power while idle.

local BG, SHOW, KEY, OP, GO = 0x0B0E12, 0x161B21, 0x262D36, 0x33414F, 0xE08A2E
local INK, DIM, BAD = 0xF2F4F6, 0x8B939C, 0xFF7A6B

local keys = {
  "7", "8", "9", "(", ")",
  "4", "5", "6", "*", "/",
  "1", "2", "3", "+", "-",
  "0", ".", "C", "<", "=",
}
local COLS, KW, KH, TOP = 5, 60, 36, 60

local expr, note = "", ""      -- what is typed; the line above it
local failed, fresh = false, false   -- fresh: expr is a result
local focus, typed = 20, true  -- typed: Enter means "=", not the ringed key
local pressed

-- ---- arithmetic: + - * / with brackets and signs ----

local function evaluate(s)
  local at = 1
  local sum

  local function peek() return s:sub(at, at) end

  local function value()
    local c = peek()
    if c == "-" then at = at + 1; return -value() end
    if c == "(" then
      at = at + 1
      local v = sum()
      if peek() ~= ")" then error("missing )", 0) end
      at = at + 1
      return v
    end
    local num = s:match("^%d*%.?%d*", at)
    local v = tonumber(num)
    if not v then error(at > #s and "not finished" or "unexpected " .. c, 0) end
    at = at + #num
    return v + 0.0             -- decimals throughout: no surprises with large numbers
  end

  local function product()
    local v = value()
    while true do
      local c = peek()
      if c == "*" then at = at + 1; v = v * value()
      elseif c == "/" then
        at = at + 1
        local d = value()
        if d == 0 then error("cannot divide by 0", 0) end
        v = v / d
      else return v end
    end
  end

  sum = function()
    local v = product()
    while true do
      local c = peek()
      if c == "+" then at = at + 1; v = v + product()
      elseif c == "-" then at = at + 1; v = v - product()
      else return v end
    end
  end

  local v = sum()
  if at <= #s then error("unexpected " .. peek(), 0) end
  return v
end

-- ---- drawing ----

local function draw_show()
  gfx.rect(0, 0, gfx.W, TOP - 4, SHOW)
  gfx.text(12, 6, note, failed and BAD or DIM, 12)
  local s = expr == "" and "0" or expr
  while gfx.text_width(s, 20) > gfx.W - 24 do s = s:sub(2) end
  gfx.text(gfx.W - 12 - gfx.text_width(s, 20), 26, s, INK, 20)
end

local function draw_key(i)
  local x = ((i - 1) % COLS) * (KW + 4) + 2
  local y = (i - 1) // COLS * (KH + 3) + TOP
  local k = keys[i]
  local c = k == "=" and GO or k:match("[%d.]") and KEY or OP
  if pressed == i then c = 0x5B6B7C end
  gfx.rect(x - 2, y - 1, KW + 4, KH + 3, BG)
  if focus == i and not typed then gfx.round(x - 2, y - 1, KW + 4, KH + 2, 11, 0x5FD0C0) end
  gfx.round(x, y, KW, KH - 1, 9, c)
  gfx.text(x + (KW - gfx.text_width(k, 20)) // 2, y + 6, k, INK, 20)
end

local function set_focus(i, by_typing)
  local old = focus
  focus, typed = i, by_typing
  draw_key(old)
  if i ~= old then draw_key(i) end
end

-- ---- input ----

local function press(k)
  failed = false
  if k == "C" then expr, note = "", ""
  elseif k == "<" then expr = expr:sub(1, -2); note = ""
  elseif k == "=" then
    if expr == "" then return end
    local ok, v = pcall(evaluate, expr)
    if ok then
      note, expr, fresh = expr .. " =", string.format("%.12g", v), true
      pcall(storage.set, "last", expr)                 -- it calculates without the card, too
    else
      note, failed = v, true
    end
    draw_show()
    return
  elseif #expr < 60 then
    if fresh and k:match("[%d.(]") then expr = "" end   -- a number starts over, a sign goes on
    if expr:find("[en]") then expr = "" end             -- 1e+20, inf, nan cannot be typed on
    expr = expr .. k
    note = ""
  end
  fresh = false
  draw_show()
end

function on_start()
  gfx.clear(BG)
  for i = 1, #keys do draw_key(i) end
  local ok, last = pcall(storage.get, "last")
  if not ok then note = "The last result cannot be read" elseif last then note = "Last result: " .. last end
  draw_show()
  app.fps(20)
end

function on_key(k)
  local step = ({ left = -1, right = 1, up = -COLS, down = COLS })[k]
  if step then
    local to = focus + step
    if to >= 1 and to <= #keys then set_focus(to, false) end
  elseif k == "ok" then press(typed and "=" or keys[focus])
  elseif k == "back" then
    if expr == "" then return false end                 -- nothing to delete: leave the app
    press("<")
  else
    if k == "x" then k = "*" elseif k == "c" then k = "C" end
    if k:match("^[%d.()+%-*/=C]$") then
      set_focus(20, true)
      press(k)
    end
  end
  return true
end

function on_touch(kind, x, y)
  if kind == "down" and y >= TOP then
    local i = x // (KW + 4) + (y - TOP) // (KH + 3) * COLS + 1
    if keys[i] and x < COLS * (KW + 4) then pressed = i; draw_key(i) end
  elseif kind == "up" and pressed then
    local i = pressed
    pressed = nil
    set_focus(i, true)
    press(keys[i])
  end
end
