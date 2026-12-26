-- Shows the direction of the player's Warband attack or guard under the crosshair.
local self = require('openmw.self')
local types = require('openmw.types')
local ui = require('openmw.ui')
local util = require('openmw.util')

local names = { [0] = 'UP', [1] = 'DOWN', [2] = 'LEFT', [3] = 'RIGHT' }
local element = nil
local shown = ''

local function show(text)
    if text == shown then return end
    shown = text
    if element then
        element:destroy()
        element = nil
    end
    if text == '' then return end
    element = ui.create {
        layer = 'HUD',
        type = ui.TYPE.Text,
        props = {
            text = text,
            textSize = 18,
            textColor = util.color.rgb(0.9, 0.8, 0.55),
            textShadow = true,
            relativePosition = util.vector2(0.5, 0.57),
            anchor = util.vector2(0.5, 0.5),
        },
    }
end

local function onFrame()
    local value = types.Actor.getWarbandDirection(self)
    if not value or types.Actor.getStance(self) ~= types.Actor.STANCE.Weapon then
        show('')
    elseif value >= 10 then
        show('BLOCK ' .. names[value - 10])
    else
        show(names[value] or '')
    end
end

return { engineHandlers = { onFrame = onFrame } }
