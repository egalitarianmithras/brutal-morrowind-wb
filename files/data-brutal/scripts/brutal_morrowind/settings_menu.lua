-- Options > Warband, also available from the main menu.
local I=require('openmw.interfaces')
local ui=require('openmw.ui')
local util=require('openmw.util')
local core=require('openmw.core')
local async=require('openmw.async')
local S=require('scripts.brutal_morrowind.settings')
local bindings=require('scripts.brutal_morrowind.input_bindings')
S.migrateLegacySettings()
local L='BrutalMorrowind'
local D=S.DEFAULTS
local labels=core.l10n(L)
local renderers={}
require('scripts.omw.settings.renderers')(function(name,render) renderers[name]=render end)
-- Labels and descriptions follow the actual pane width, with the control at the
-- right edge. This keeps compact windows usable without wasting larger ones.
I.Settings.registerRenderer('brutalCompact',function(value,set,argument)
    local opts=argument.options
    if argument.disabled then
        local copy={disabled=true}
        if opts then
            for k,v in pairs(opts) do copy[k]=v end
        end
        opts=copy
    end
    return {type=ui.TYPE.Flex,props={autoSizeWidth=false},external={stretch=1},content=ui.content{
        {type=ui.TYPE.Flex,external={stretch=1},props={horizontal=true,autoSizeWidth=false,arrange=ui.ALIGNMENT.Center},content=ui.content{
            {template=I.MWUI.templates.textParagraph,external={grow=1},props={text=labels(argument.key),size=util.vector2(185,0)}},
            {template=I.MWUI.templates.interval},
            renderers[argument.renderer](value,set,opts),
        }},
        {template=I.MWUI.templates.textParagraph,external={stretch=1},props={text=labels(argument.key..'Description'),size=util.vector2(0,0),relativeSize=util.vector2(1,0)}},
    }}
end)
-- A slider: click or drag on the bar, or step with the buttons.
renderers.warbandSlider=function(value,set,opts)
    local low,high,step,width=opts.min,opts.max,opts.step,160
    local function choose(v)
        v=math.max(low,math.min(high,math.floor(v/step+0.5)*step))
        if v~=value then set(v) end
    end
    local function pointed(e)
        if e.button==1 then choose(low+(high-low)*e.offset.x/width) end
    end
    local function bar(size,color)
        return {type=ui.TYPE.Image,props={resource=ui.texture{path='white'},size=size,color=color}}
    end
    local function button(text,delta)
        return {template=I.MWUI.templates.textNormal,props={text=text},
            events={mouseClick=async:callback(function() choose(value+delta) end)}}
    end
    local gap={template=I.MWUI.templates.interval}
    return {type=ui.TYPE.Flex,props={horizontal=true,arrange=ui.ALIGNMENT.Center},content=ui.content{
        button(' < ',-step),
        {type=ui.TYPE.Widget,props={size=util.vector2(width,14)},content=ui.content{
            bar(util.vector2(width,14),util.color.rgb(0.15,0.13,0.1)),
            bar(util.vector2(width*(value-low)/(high-low),14),util.color.rgb(0.79,0.65,0.38)),
            -- On top, so the pointer offset is measured along the whole bar.
            {type=ui.TYPE.Widget,props={size=util.vector2(width,14)},
                events={mousePress=async:callback(pointed),mouseMove=async:callback(pointed)}},
        }},
        button(' > ',step),
        gap,
        {template=I.MWUI.templates.textNormal,props={text=opts.tenths and (value==0 and 'Off' or string.format('%.1f s',value/10))
            or tostring(value)..'%'}},
    }}
end
-- Without the imported Dark Messiah data the page says which components are off.
I.Settings.registerPage{key='BrutalMorrowind',l10n=L,name='PageName',
    description=S.darkMessiahData and 'PageDescription' or 'PageDescriptionNoDarkMessiah'}
local function settingArg(key,renderer,argument,disabled)
    if renderer=='checkbox' then argument={l10n=L,trueLabel='On',falseLabel='Off'} end
    return {key=key,renderer=renderer,options=argument,disabled=disabled==true}
end
local function setting(key,renderer,argument)
    return {key=key,renderer='brutalCompact',argument=settingArg(key,renderer,argument,false),name='Blank',default=D[key]}
end
local options={setting('enabled','checkbox'),setting('allowThirdPerson','checkbox'),
    {key='kickBinding',renderer='inputBinding',argument={key=bindings.KICK,type='trigger'},name='Blank',default=D.kickBinding},
    {key='grabBinding',renderer='inputBinding',argument={key=bindings.GRAB,type='trigger'},name='Blank',default=D.grabBinding},
    {key='sprintBinding',renderer='inputBinding',argument={key=bindings.SPRINT,type='action'},name='Blank',default=D.sprintBinding},
    {key='wipeBinding',renderer='inputBinding',argument={key=bindings.WIPE,type='trigger'},name='Blank',default=D.wipeBinding},
    setting('firstPersonBody','checkbox'),
    setting('firstPersonIdleHands','checkbox'),
    setting('warbandDirectionSensitivity','warbandSlider',{min=25,max=300,step=5}),
    setting('warbandWalkRate','warbandSlider',{min=40,max=100,step=5}),
    setting('warbandRunRate','warbandSlider',{min=40,max=100,step=5}),
    setting('warbandSoundVolume','warbandSlider',{min=0,max=300,step=5}),
    setting('warbandKatanaAnimations','checkbox'),
    setting('directionAssist','checkbox'),
    setting('warbandMovement','checkbox'),
    setting('guaranteedHits','checkbox'),
    setting('nativeQols','checkbox'),
    setting('playerBlockDifficulty','select',{l10n=L,items={'fair','easy','simple'}}),
    setting('locationalDamage','checkbox'),
    setting('playerRagdollDeath','checkbox'),
    setting('brokenEquipment','checkbox'),
    setting('dismemberSlowMotion','checkbox'),
}
for _,key in ipairs({
    'firstPersonAnimations','cameraMotionMovement','dualWieldEnabled','npcAnimations','meleeGeometry',
    'ragdollEnabled','ragdollWeaponDrop','deathSceneEnabled','dynamicProps','objectGrabEnabled',
    'kickEnabled','kickAlwaysRagdoll','slideEnabled','activeBlockEnabled','shieldBashEnabled','parryEnabled',
    'clinchEnabled','attackCombosEnabled','fastAttacksEnabled','swapSideAttacks','wallBounceEnabled','npcAiTweaks','npcStagger','woundedNpcs','npcFlee','npcWeaponPickup','hitRecovery',
    'groundFinisherEnabled','backstabEnabled','groundFinisherHealth',
    'dismemberment','corpseDismemberment','damageFlash','lowHealthVignette','bloodEffects','sparkEffects',
    'bloodDecals','weaponBlood','worldBlood','combatSounds','heroVoice','deathVoiceInterrupt','slideFxEnabled','clinchFxEnabled',
}) do
    if key=='ragdollWeaponDrop' or key=='groundFinisherHealth' then
        options[#options+1]=setting(key,'number',{integer=true,min=0,max=100})
    else
        options[#options+1]=setting(key,type(D[key])=='string' and 'select' or 'checkbox',
            type(D[key])=='string' and {l10n=L,items={'darkMessiah','morrowind'}} or nil)
    end
end
I.Settings.registerGroup{key=S.GROUP,page='BrutalMorrowind',l10n=L,name='GroupName',permanentStorage=true,order=0,settings=options}

local lastIdleHandsDisabled=nil
local function updateIdleHandsDisabled()
    local disabled=not (S.section():get('enabled')~=false and S.section():get('firstPersonBody')~=false)
    if disabled==lastIdleHandsDisabled then return end
    lastIdleHandsDisabled=disabled
    I.Settings.updateRendererArgument(S.GROUP,'firstPersonIdleHands',settingArg('firstPersonIdleHands','checkbox',nil,disabled))
end
updateIdleHandsDisabled()
S.section():subscribe(async:callback(updateIdleHandsDisabled))
