-- omashot: Hyprland rules for the capture overlay. Load it from ~/.config/hypr/hyprland.lua:
--   dofile("/usr/share/omashot/omashot.lua")
-- The overlay shows a frozen screenshot, so it must appear instantly, without fade or slide.
hl.layer_rule({ match = { namespace = "^omashot$" }, no_anim = true, animation = "none" })
