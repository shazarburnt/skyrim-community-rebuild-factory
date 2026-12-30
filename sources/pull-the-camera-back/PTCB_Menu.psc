Scriptname PTCB_Menu extends SKI_ConfigBase
{Pull the Camera Back 1.0.0 by shazarburnt.
Lets the mouse wheel pull the third person camera farther back than the game allows.
Two sliders. Nothing is written to your ini files; every value lives in memory only,
so taking the mod out puts the camera back to the game's own on the next start.}

; How the game places the camera behind you (units, 21.3 to the foot):
;   distance = fVanityModeMinDist + (fVanityModeMaxDist - fVanityModeMinDist) * zoom
; zoom runs from fMinCurrentZoom (-0.2) to 1.0 and one wheel click adds fMouseWheelZoomIncrement.
; Raising only the maximum breaks the near end and makes every click huge,
; so the near limit, the click and the glide speed are worked out again to fit.

float Property Feet = 75.0 Auto Hidden
float Property Clicks = 20.0 Auto Hidden

float Property UNITS_PER_FOOT = 21.3333 AutoReadOnly Hidden
float Property GAME_MAX = 600.0 AutoReadOnly Hidden    ; the game's own limit, 28 feet
float Property GAME_NEAR = 66.0 AutoReadOnly Hidden    ; closest the game goes before first person
float Property GAME_FLY = 2400.0 AutoReadOnly Hidden   ; the game's own limit while flying

int oidFeet = -1
int oidClicks = -1
int oidReset = -1

int Function GetVersion()
	return 1
EndFunction

Event OnConfigInit()
	ModName = "Pull the Camera Back"
EndEvent

Event OnGameReload()
	parent.OnGameReload()
	Apply()
EndEvent

Event OnPageReset(string page)
	SetCursorFillMode(TOP_TO_BOTTOM)
	AddHeaderOption("Mouse wheel, third person")
	oidFeet = AddSliderOption("How far back", Feet, FeetFormat(Feet))
	oidClicks = AddSliderOption("Wheel clicks, close to far", Clicks, "{0} clicks")
	AddEmptyOption()
	oidReset = AddTextOption("The game's own camera", "Put it back")
EndEvent

string Function FeetFormat(float v)
	if v <= 28.0
		return "{0} feet, the game's own"
	elseif v <= 50.0
		return "{0} feet, a few steps back"
	elseif v <= 90.0
		return "{0} feet, room to breathe"
	elseif v <= 140.0
		return "{0} feet, take in the view"
	endif
	return "{0} feet, eagle's eye"
EndFunction

Event OnOptionSliderOpen(int option)
	if option == oidFeet
		SetSliderDialogStartValue(Feet)
		SetSliderDialogDefaultValue(75.0)
		SetSliderDialogRange(28.0, 200.0)
		SetSliderDialogInterval(1.0)
	elseif option == oidClicks
		SetSliderDialogStartValue(Clicks)
		SetSliderDialogDefaultValue(20.0)
		SetSliderDialogRange(8.0, 60.0)
		SetSliderDialogInterval(1.0)
	endif
EndEvent

Event OnOptionSliderAccept(int option, float value)
	if option == oidFeet
		SetFeet(value)
		SetSliderOptionValue(oidFeet, Feet, FeetFormat(Feet))
	elseif option == oidClicks
		SetClicks(value)
		SetSliderOptionValue(oidClicks, Clicks, "{0} clicks")
	endif
EndEvent

Event OnOptionSelect(int option)
	if option == oidReset
		SetBoth(28.0, 16.0)
		SetSliderOptionValue(oidFeet, Feet, FeetFormat(Feet), true)
		SetSliderOptionValue(oidClicks, Clicks, "{0} clicks")
	endif
EndEvent

Event OnOptionDefault(int option)
	if option == oidFeet
		SetFeet(75.0)
		SetSliderOptionValue(oidFeet, Feet, FeetFormat(Feet))
	elseif option == oidClicks
		SetClicks(20.0)
		SetSliderOptionValue(oidClicks, Clicks, "{0} clicks")
	endif
EndEvent

Event OnOptionHighlight(int option)
	if option == oidFeet
		SetInfoText("How far the mouse wheel can pull the camera back. The game stops at 28 feet. Walls still stop the camera indoors.")
	elseif option == oidClicks
		SetInfoText("How many clicks of the wheel from close up to all the way back. More clicks makes each one a smaller step. The game uses 16.")
	elseif option == oidReset
		SetInfoText("Sets both sliders to the game's own camera: 28 feet, 16 clicks.")
	endif
EndEvent

Function SetFeet(float v)
	SetBoth(v, Clicks)
EndFunction

Function SetClicks(float v)
	SetBoth(Feet, v)
EndFunction

Function SetBoth(float f, float c)
	if f < 28.0
		f = 28.0
	elseif f > 200.0
		f = 200.0
	endif
	if c < 8.0
		c = 8.0
	elseif c > 60.0
		c = 60.0
	endif
	Feet = f
	Clicks = c
	Apply()
EndFunction

Function Apply()
	float far = Feet * UNITS_PER_FOOT
	if Feet <= 28.0
		far = GAME_MAX
	endif
	float near = Utility.GetINIFloat("fVanityModeMinDist:Camera")
	float span = far - near
	if span < 100.0
		return
	endif
	float lowest = (GAME_NEAR - near) / span
	if lowest > -0.005
		lowest = -0.005
	endif
	float click = (1.0 - lowest) / Clicks
	float fly = GAME_FLY / far
	if fly < 1.0
		fly = 1.0
	endif
	Utility.SetINIFloat("fVanityModeMaxDist:Camera", far)
	Utility.SetINIFloat("fMinCurrentZoom:Camera", lowest)
	Utility.SetINIFloat("fMouseWheelZoomIncrement:Camera", click)
	Utility.SetINIFloat("fMouseWheelZoomSpeed:Camera", 0.8 * click / 0.075)
	Utility.SetINIFloat("fVanityModeMaxDistFlyMult:Camera", fly)
EndFunction
