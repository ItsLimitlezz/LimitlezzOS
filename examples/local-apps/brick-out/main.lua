-- Brick Out: a small game at 60 frames per second.
-- Move with a finger, the trackball, or A and D. Click or tap to serve.
-- Each frame redraws only the ball, the paddle and a brick that was hit.

local BG = 0x0A0C16
local COLORS = { 0xE5484D, 0xE08A2E, 0xE3C541, 0x46B68C, 0x4C8DF0 }
local COLS, ROWS, BW, BH = 10, 5, 32, 12
local TOP, FLOOR, PAD_Y = 36, gfx.H, gfx.H - 16

local pad_w = 56
local pad, old_pad = 132, 132        -- left edge
local bx, by, vx, vy                 -- ball center, pixels per second
local ox, oy                         -- where the ball was drawn
local bricks, left
local score, lives, level = 0, 3, 1
local best                           -- nil: not known, the SD card did not answer
local unsaved                        -- the best score could not be saved
local state = "serve"                -- serve, play, over

local ball = gfx.sprite({
  "..####..",
  ".#oo###.",
  "#oo#####",
  "#o######",
  "########",
  "########",
  ".######.",
  "..####..",
}, { ["#"] = 0xD8DEE6, ["o"] = 0xFFFFFF })

local heart = gfx.sprite({
  ".##.##.",
  "#######",
  "#######",
  ".#####.",
  "..###..",
  "...#...",
}, { ["#"] = 0xE5484D })

local function center(y, s, c, size)
  gfx.text((gfx.W - gfx.text_width(s, size)) // 2, y, s, c, size)
end

local function draw_top()
  gfx.rect(0, 0, gfx.W, 22, 0x151A2B)
  gfx.text(8, 3, "Score " .. score, 0xF2F4F6, 14)
  center(4, "Level " .. level .. "   Best " .. (best or "?"), 0x8B93B0, 12)
  for i = 1, lives do gfx.draw(heart, gfx.W - 22 * i, 5, 2) end
end

local function brick_at(c, r) return bricks[r * COLS + c + 1] end

local function draw_brick(c, r)
  local x, y = c * BW, TOP + r * BH
  gfx.rect(x, y, BW, BH, BG)
  if brick_at(c, r) then gfx.round(x + 1, y + 1, BW - 2, BH - 2, 3, COLORS[r + 1]) end
end

local function draw_message()
  gfx.rect(0, 112, gfx.W, 64, BG)
  if state == "serve" then
    center(124, "Tap or click to serve", 0xC8CEDC, 16)
  elseif state == "over" then
    center(114, "Game over", 0xF2F4F6, 20)
    center(142, "Tap or click to play again", 0xC8CEDC, 14)
    if unsaved then center(160, "SD card problem: this score is not saved", 0xE08A2E, 12) end
  end
end

local function draw_pad()
  gfx.rect(old_pad, PAD_Y, pad_w, 8, BG)
  gfx.round(pad, PAD_Y, pad_w, 8, 4, 0x5FD0C0)
  old_pad = pad
end

-- wipe the ball where it was, and put back the bricks it covered
local function wipe_ball()
  gfx.rect(ox - 4, oy - 4, 8, 8, BG)
  for r = (oy - 4 - TOP) // BH, (oy + 3 - TOP) // BH do
    for c = (ox - 4) // BW, (ox + 3) // BW do
      if r >= 0 and r < ROWS and c >= 0 and c < COLS and brick_at(c, r) then draw_brick(c, r) end
    end
  end
end

local function draw_ball()
  if ox then wipe_ball() end
  ox, oy = math.floor(bx), math.floor(by)
  gfx.draw(ball, ox - 4, oy - 4)
end

local function hold_ball()           -- on the paddle, waiting for the serve
  bx, by = pad + pad_w / 2, PAD_Y - 5
end

local function new_level()
  bricks, left = {}, COLS * ROWS
  for i = 1, left do bricks[i] = true end
  gfx.clear(BG)
  for r = 0, ROWS - 1 do for c = 0, COLS - 1 do draw_brick(c, r) end end
  state, ox = "serve", nil
  hold_ball()
  draw_top()
  draw_message()
  draw_pad()
  draw_ball()
end

local function serve()
  if state == "over" then
    score, lives, level, unsaved = 0, 3, 1, false
    new_level()
  elseif state == "serve" then
    state = "play"
    local speed = 130 + 20 * level
    local a = math.random() * 0.8 - 0.4
    vx, vy = speed * math.sin(a), -speed * math.cos(a)
    draw_message()
  end
end

-- An unknown best score is not 0: saving over it could replace a better one.
local function read_best()
  local ok, v = pcall(storage.get, "best", 0)
  if ok then best = v end
end

local function keep_best()
  if not best then read_best() end
  if best and score <= best then return end
  if best and pcall(storage.set, "best", score) then best = score else unsaved = true end
end

local function lose_ball()
  lives = lives - 1
  if lives == 0 then
    state = "over"
    keep_best()
  else
    state = "serve"
    hold_ball()
  end
  draw_top()
  draw_message()
end

local function hit_brick()
  local r = math.floor((by - TOP) / BH)
  if r < 0 or r >= ROWS then return end
  local c = math.floor(bx / BW)
  if c < 0 or c >= COLS or not brick_at(c, r) then return end
  bricks[r * COLS + c + 1] = false
  left = left - 1
  score = score + 10 * (ROWS - r)
  draw_brick(c, r)
  draw_top()
  return true
end

-- small steps, so that a fast ball never jumps over a brick or the paddle
local function step(t)
  local px = bx
  bx, by = bx + vx * t, by + vy * t
  if bx < 4 then bx, vx = 4, math.abs(vx) elseif bx > gfx.W - 4 then bx, vx = gfx.W - 4, -math.abs(vx) end
  if by < 26 then by, vy = 26, math.abs(vy) end
  if hit_brick() then
    if px // BW ~= bx // BW and math.abs(vx) > math.abs(vy) then vx = -vx else vy = -vy end
  end
  if vy > 0 and by >= PAD_Y - 4 and by < PAD_Y + 6 and bx > pad - 4 and bx < pad + pad_w + 4 then
    -- the further from the middle, the flatter it leaves
    local speed = math.sqrt(vx * vx + vy * vy) * 1.01
    local a = ((bx - pad) / pad_w - 0.5) * 2.1
    vx, vy = speed * math.sin(a), -speed * math.cos(a)
    by = PAD_Y - 4
  end
end

local function move_to(x)
  pad = math.floor(math.max(0, math.min(gfx.W - pad_w, x)))
end

function on_start()
  read_best()
  app.fps(60)
  new_level()
end

function on_frame(dt)
  if state == "play" then
    local t = math.min(dt, 50) / 1000
    local n = math.ceil(math.max(math.abs(vx), math.abs(vy)) * t / 3)
    for _ = 1, n do step(t / n) end
    if by > FLOOR then lose_ball() end
    if left == 0 then level = level + 1; new_level() end
  elseif state == "serve" then
    hold_ball()
  end
  if pad ~= old_pad then draw_pad() end
  if state ~= "over" and (bx // 1 ~= ox or by // 1 ~= oy) then
    draw_ball()
    if by > PAD_Y - 6 then draw_pad() end      -- the ball's old spot may have cut into it
  end
end

function on_key(k)
  if k == "left" then move_to(pad - 24)
  elseif k == "right" then move_to(pad + 24)
  elseif k == "a" then move_to(pad - 32)
  elseif k == "d" then move_to(pad + 32)
  elseif k == "ok" or k == " " then serve() end
end                                            -- "back" is not taken, so it leaves the game

function on_touch(kind, x, y)
  if kind == "down" and state ~= "play" then serve() end
  if kind ~= "up" then move_to(x - pad_w / 2) end
end
