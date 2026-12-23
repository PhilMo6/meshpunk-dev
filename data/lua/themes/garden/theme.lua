-- Garden — a sunny garden scene drawn procedurally: gradient sky, sun + rays,
-- clouds, a white picket fence, grass tufts, butterflies, and a row of flowers
-- (stem, leaves, petaled bloom). A light theme so dark text reads over it; the
-- busy planting sits low while the sky up top stays clean for UI text. The
-- flowers/grass are re-rolled each time the wallpaper draws.
return {
    name = "Garden",
    apply = function(t)
        t.set_palette {
            scr      = "#bfe3f2",   -- soft sky
            card     = "#ffffff",
            text     = "#2a3a1c",   -- dark leaf green
            grey     = "#9fc49a",
            accent   = "#8fd35e",   -- light leaf green (buttons / highlight)
            btn_text = "#2a3a1c",   -- dark leaf green (matches body text)
            highlight   = "#c2417a",   -- rose bloom (strong emphasized text)
            accent_text = "#5a48b0",   -- iris violet (secondary emphasized text)
            dark     = false,
        }

        -- Seed from clock + a heap address so the garden differs per draw.
        local seed = math.floor(t.now() or 0)
        local addr = tostring({}):match("0x(%x+)")
        if addr then seed = seed + (tonumber(addr, 16) or 0) end
        math.randomseed(seed)
        math.random(); math.random()

        t.background.procedural(function(c, w, h)
            -- Sizes are for a 240 px short side. across(n) is n things along a
            -- 320 px width, more of them on a wider screen.
            local s = math.min(w, h) / 240
            local function size(v) return math.max(1, math.floor(v * s + 0.5)) end
            local function across(n) return math.floor(n * math.max(1, w / (320 * s)) + 0.5) end

            local function circle(cx, cy, r, color, opa)
                c:draw_rect({ x1 = cx - r, y1 = cy - r, x2 = cx + r, y2 = cy + r,
                              radius = r, bg_color = color, bg_opa = opa or 255 })
            end

            local groundY = math.floor(h * 0.62)

            -- Sky: blue up top fading paler toward the horizon.
            local SKY = 22
            for i = 0, SKY - 1 do
                local y1 = math.floor(i * groundY / SKY)
                local y2 = math.floor((i + 1) * groundY / SKY) - 1
                local f  = i / (SKY - 1)
                c:draw_rect({ x1 = 0, y1 = y1, x2 = w - 1, y2 = y2,
                              bg_color = t.hsv(205, 0.45 - 0.32 * f, 0.97), bg_opa = 255 })
            end

            -- Sun + rays (top-right), with a soft glow.
            local sx, sy = w - size(46), size(40)
            circle(sx, sy, size(30), "#fff2a0", 90)
            for k = 0, 7 do
                local a = k * math.pi / 4
                c:draw_line({ p1 = { x = sx + math.cos(a) * size(26), y = sy + math.sin(a) * size(26) },
                              p2 = { x = sx + math.cos(a) * size(36), y = sy + math.sin(a) * size(36) },
                              color = "#ffd83a", width = size(3), opa = 220 })
            end
            circle(sx, sy, size(20), "#ffd83a", 255)

            -- Clouds, up to the sun.
            local function cloud(x, y, r)
                circle(x, y, r, "#ffffff"); circle(x + r, y + size(2), r * 0.8, "#ffffff")
                circle(x - r, y + size(2), r * 0.8, "#ffffff"); circle(x, y + r * 0.5, r * 1.1, "#ffffff")
            end
            local CLOUDS = { { 72, 42, 13 }, { 176, 26, 10 }, { 282, 46, 11 }, { 378, 28, 14 } }
            for _, k in ipairs(CLOUDS) do
                if size(k[1]) < sx then cloud(size(k[1]), size(k[2]), size(k[3])) end
            end

            -- Butterflies fluttering in the sky.
            local function butterfly(x, y, col)
                circle(x - size(3), y, size(3), col); circle(x + size(3), y, size(3), col)
                circle(x - size(3), y + size(4), size(2), col); circle(x + size(3), y + size(4), size(2), col)
                c:draw_line({ p1 = { x = x, y = y - size(3) }, p2 = { x = x, y = y + size(5) },
                              color = "#333333", width = size(1), opa = 255 })
            end
            local FLIERS = { { 118, 74, "#ff8c3a" }, { 228, 96, "#b06bff" }, { 330, 62, "#ff7fae" }, { 428, 72, "#ff8c3a" } }
            for _, k in ipairs(FLIERS) do
                if size(k[1]) < w then butterfly(size(k[1]), size(k[2]), k[3]) end
            end

            -- Ground: green, darkening toward the bottom.
            local GB = 10
            for i = 0, GB - 1 do
                local y1 = groundY + math.floor(i * (h - groundY) / GB)
                local y2 = groundY + math.floor((i + 1) * (h - groundY) / GB) - 1
                local f  = i / (GB - 1)
                c:draw_rect({ x1 = 0, y1 = y1, x2 = w - 1, y2 = y2,
                              bg_color = t.hsv(110, 0.55, 0.55 - 0.18 * f), bg_opa = 255 })
            end

            -- White picket fence along the horizon (behind the flowers).
            local fy, PN = groundY - size(2), across(7)
            c:draw_rect({ x1 = size(10), y1 = fy - size(14), x2 = w - size(10), y2 = fy - size(10),
                          bg_color = "#e8e8df", bg_opa = 255 })   -- rail
            for i = 0, PN - 1 do
                local px = size(16) + i * ((w - size(32)) / (PN - 1))
                c:draw_rect({ x1 = px - size(4), y1 = fy - size(22), x2 = px + size(4), y2 = fy + size(6),
                              radius = 1, bg_color = "#f4f4ee", bg_opa = 255 })
                c:draw_triangle({ p1 = { x = px - size(4), y = fy - size(22) }, p2 = { x = px + size(4), y = fy - size(22) },
                                  p3 = { x = px, y = fy - size(30) }, bg_color = "#f4f4ee", bg_opa = 255 })
            end

            -- Grass tufts.
            local GRASS = { "#3f9a3a", "#4fb04a", "#2f8a2f", "#5fbf52" }
            for _ = 1, across(40) do
                local gx = math.random(0, w - 1)
                local gh = size(math.random(6, 16))
                c:draw_line({ p1 = { x = gx, y = groundY + size(4) },
                              p2 = { x = gx + math.random(-size(3), size(3)), y = groundY + size(4) - gh },
                              color = GRASS[math.random(1, #GRASS)], width = size(2), opa = 255 })
            end

            -- Flowers: stem, two leaves, a petaled bloom with a yellow center.
            local PETAL = { "#e23b6b", "#ffd23a", "#ff7fae", "#b06bff", "#ff8c3a", "#ffffff", "#e2493b" }
            local FN = across(6)
            for i = 0, FN - 1 do
                local fx = size(26) + i * ((w - size(52)) / (FN - 1)) + math.random(-size(8), size(8))
                local bloomY = groundY - size(math.random(34, 70))
                local stemTop = bloomY + size(6)
                c:draw_line({ p1 = { x = fx, y = groundY + size(2) }, p2 = { x = fx, y = stemTop },
                              color = "#2f8a2f", width = size(3), opa = 255 })
                local ly = (groundY + stemTop) / 2
                c:draw_triangle({ p1 = { x = fx, y = ly }, p2 = { x = fx + size(14), y = ly - size(3) },
                                  p3 = { x = fx + size(2), y = ly - size(11) }, bg_color = "#3aa83a", bg_opa = 255 })
                c:draw_triangle({ p1 = { x = fx, y = ly + size(8) }, p2 = { x = fx - size(14), y = ly + size(5) },
                                  p3 = { x = fx - size(2), y = ly - size(3) }, bg_color = "#3aa83a", bg_opa = 255 })
                local pc = PETAL[math.random(1, #PETAL)]
                local pr = size(math.random(7, 10))
                for k = 0, 5 do
                    local a = k * math.pi / 3 + math.random() * 0.15
                    circle(fx + math.cos(a) * pr, bloomY + math.sin(a) * pr, math.floor(pr * 0.7), pc)
                end
                circle(fx, bloomY, math.floor(pr * 0.6), "#ffcf33")
            end
        end)
    end,
}
