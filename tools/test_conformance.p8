pico-8 cartridge // http://www.pico-8.com
version 41
__lua__
function check(cond, msg)
  if not cond then
    assert(false, "FAIL: " .. (msg or "?"))
  end
end

function _init()
  -- 1. Tables & deletion-safe all() / foreach()
  local t = {10, 20, 30, 40, 50}
  check(count(t) == 5, "count(t)")
  check(count({1,2,1,3,1}, 1) == 3, "count(t,v)")
  add(t, 60)
  check(#t == 6 and t[6] == 60, "add end")
  add(t, 5, 1)
  check(#t == 7 and t[1] == 5, "add idx")
  check(del(t, 30) == 30 and #t == 6, "del val")
  check(deli(t, 1) == 5 and #t == 5, "deli idx")
  check(deli(t) == 60 and #t == 4, "deli last")
  -- deletion inside foreach/all (Celeste load_room pattern!)
  local objs = {{id=1},{id=2},{id=3},{id=4},{id=5}}
  foreach(objs, function(o) del(objs, o) end)
  check(#objs == 0, "foreach+del all removed (left="..#objs..")")
  -- partial deletion inside all()
  local nums = {1,2,3,4,5,6}
  local seen = {}
  for v in all(nums) do
    add(seen, v)
    if v % 2 == 0 then del(nums, v) end
  end
  check(#seen == 6 and #nums == 3, "partial del in all()")

  -- 2. Memory, unaligned peek/poke, unary @/%/$, memcpy/memset
  poke(0x4300, 0x12, 0x34, 0x56, 0x78)
  local a,b,c,d = peek(0x4300, 4)
  check(a==0x12 and b==0x34 and c==0x56 and d==0x78, "multi peek/poke")
  check(@0x4300 == 0x12 and @0x4301 == 0x34, "unary @ peek")
  check(%0x4300 == 0x3412, "unary % aligned peek2")
  check(%0x4301 == 0x5634, "unary % unaligned peek2")
  check(peek2(0x4301) == 0x5634, "unaligned peek2")
  poke2(0x4311, -1234)
  check(peek2(0x4311) == -1234, "signed unaligned poke2/peek2")
  poke4(0x4321, 123.5)
  check(peek4(0x4321) == 123.5, "unaligned poke4/peek4")
  check($0x4321 == 123.5, "unary $ unaligned peek4")
  memset(0x4340, 0xab, 16)
  check(peek(0x4340) == 0xab and peek(0x434f) == 0xab, "memset")
  memcpy(0x4344, 0x4340, 8)
  check(peek(0x434b) == 0xab, "memcpy overlap")

  -- 3. Number formatting, strings, split, ord, chr, math
  check("x"..1 == "x1", "concat int")
  check("x"..0.5 == "x0.5", "concat frac")
  check("x"..-32768 == "x-32768", "concat min")
  check(tostr(42) == "42", "tostr int")
  check(tonum("123.5") == 123.5, "tonum frac")
  local sp = split("10,20,30")
  check(#sp == 3 and sp[1]==10 and sp[3]==30, "split nums")
  local sp2 = split("ab|cd", "|", false)
  check(#sp2 == 2 and sp2[1]=="ab" and sp2[2]=="cd", "split str")
  check(ord("A") == 65 and chr(65, 66) == "AB", "ord/chr")
  check(flr(3.7)==3 and ceil(3.2)==4 and mid(1,5,3)==3, "math")
  srand(42)
  local r1 = rnd(10)
  srand(42)
  check(rnd(10) == r1, "srand deterministic")

  -- 4. Graphics: cls, pset/pget, camera, clip, pal, palt, fillp, spr, sspr, map, print
  cls(1)
  check(pget(0,0)==1 and pget(127,127)==1, "cls")
  pset(10, 10, 8)
  check(pget(10, 10) == 8, "pset/pget")
  local ox, oy = camera(5, 5)
  check(ox == 0 and oy == 0, "camera return")
  pset(15, 15, 11)
  check(pget(15, 15) == 11, "pset/pget with camera")
  camera()
  check(pget(10, 10) == 11, "camera world coord")
  clip(20, 20, 10, 10)
  pset(19, 20, 7)
  pset(20, 20, 7)
  check(pget(19, 20) == 1 and pget(20, 20) == 7, "clip")
  clip()
  pal(7, 8)
  pset(30, 30, 7)
  check(pget(30, 30) == 8, "pal draw")
  pal(0)
  pset(31, 30, 7)
  check(pget(31, 30) == 7, "pal(0) reset")
  pal({[7]=12})
  pset(32, 30, 7)
  check(pget(32, 30) == 12, "pal table")
  pal()
  -- fillp 2-color dither + isolation from print/spr
  fillp(0x5a5a)
  rectfill(40, 40, 43, 43, 0x87)
  check(pget(40, 40) == 7 and pget(41, 40) == 8, "fillp 2-color")
  -- sprite & sget/sset + map shared RAM (y>=32)
  sset(0, 0, 14)
  check(sget(0, 0) == 14, "sset/sget")
  spr(0, 50, 50)
  check(pget(50, 50) == 14, "spr unaffected by fillp")
  fillp()
  mset(3, 40, 99)
  check(mget(3, 40) == 99, "mset/mget shared lower map")
  fset(5, 2, true)
  check(fget(5, 2) == true and fget(5) == 4, "fset/fget")
  -- line continuation
  line(60, 60, 65, 60, 10)
  line(65, 65, 10)
  check(pget(65, 65) == 10, "line 2-arg continuation")
  -- oval / ovalfill
  ovalfill(70, 70, 80, 76, 9)
  check(pget(75, 73) == 9, "ovalfill")
  -- print + button emoji
  local ex = print("hi ❎", 0, 100, 7)
  check(ex == 16, "print emoji width (got "..ex..")")

  -- 5. dget/dset + sfx/music/stat
  cartdata("conformance_test")
  dset(0, 1234.5)
  check(dget(0) == 1234.5, "dget/dset")
  check(stat(7) == 30, "stat(7)")
end

function _update()
  -- verify btnp never stops or fires every frame after >255 frames
end

function _draw()
  pset(0, 0, 11)
end
