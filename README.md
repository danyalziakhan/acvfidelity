# ACV Fidelity

ReShade add-on that takes Assassin's Creed Valhalla's graphics past the game's highest settings. It covers level
of detail, ambient occlusion, sky and ambient light, indirect lighting, sun shadows and reflections. It works inside
the game's own renderer and changes the game's own shaders. The game's art direction is kept.

## What it does

- **Level of detail.** Buildings, rocks and trees keep their detailed models farther away. Foliage and nearby
  clutter get their own distances. Grass and small plants reach much farther instead of ending in bare terrain.
  A shorter fade hides the switch between detail levels.
- **Ambient occlusion.** Contact shade under objects and in corners is fuller and steadier. In the Fidelity presets
  light passes behind grass and thin plants, so they leave fewer dark halos. Shade also reaches sunlit spots such
  as plant bases and gaps between stones. Far trees and hills keep their shade up to 1 km.
- **Sky and ambient light.** Shade gets a little more bounce light by day and less at night. The sky light has its
  own value by day and at night too. Sky and bounce light come more from where a spot is open.
- **Indirect lighting.** Light bounces from nearby surfaces into shade and takes on their color. It matches the
  ambient occlusion, because both see the same surroundings.
- **Screen-space shadows.** They add the sun shadows the game's shadow maps miss. Contact shadows stay sharp where
  things touch, like a rope on planks. Distant shadows give far trees and terrain their shade. They only darken
  sunlight, never the shade itself.
- **Screen-space reflections (Surfaces).** Wet stone, metal and polished wood reflect what is around them on
  screen. Where that isn't on screen, the game's own reflection stays. Specular occlusion darkens reflections in
  covered spots such as the inside of a bowl.
- **Screen-space reflections (Water).** Reeds, posts and other thin things reflect sharper. Far water looks less
  milky and keeps its reflection at low angles. The Fidelity presets trace at a higher resolution, and
  a smooth upscale removes the steps along reflected edges. Reflections don't trail behind when the camera moves.
  When a reflection leaves the screen, the water shows what the camera saw there before instead of a hazy sky.
  The idea is inspired by radiance caching.

Each one has presets: Game, Fidelity I, Fidelity II and Fidelity III. Game is the game's own look. Fidelity II is the
default.

The **Enabled** box at the top of the window switches everything on and off. Off gives the game's own graphics.
Your settings stay as they are. **F11** does the same while playing, at most once a second. You can pick
another key next to it. "Fidelity: On" or "Fidelity: Off" shows for a few seconds after the key.

## Requirements

- ReShade 6.8 or newer with add-on support.
- The current version of the game from Steam, Ubisoft Connect or Ubisoft+.

## Installing

1. Install ReShade 6.8 or newer with add-on support.
2. Copy `acvfidelity.addon64` next to `ACValhalla.exe` in the game folder.
3. Start the game and open the ReShade overlay to find the **ACV Fidelity** window.

## Settings

Open the ReShade overlay to find the **ACV Fidelity** window. Every change applies right away. No restart is
needed.

The **Preset** below the toggle key sets every section at once. It shows Custom when the sections differ. The
sections start folded. Click a section's name to open it. Settings that don't apply right now are grayed out.

![The ACV Fidelity window with the sections folded](nexus/1-window.png)

**Level of detail**

| Preset | Detail distance | Clutter | Objects | Foliage | Streaming distance | Model fade |
|---|---|---|---|---|---|---|
| Game | 1.0x | 1.0x | 1.0x | 1.0x | 1.0x | 0.50 s |
| Fidelity I | 1.5x | 2.5x | 1.67x | 1.67x | 2.0x | 0.40 s |
| Fidelity II | 2.0x | 3.75x | 2.33x | 2.33x | 2.0x | 0.30 s |
| Fidelity III | 2.5x | 5.0x | 3.0x | 3.0x | 2.0x | 0.20 s |

- **Detail distance** is how far away objects keep their detailed models. Up to 2.5x.
- **Clutter distance** is how far out grass and small plants appear and how detailed they stay. Up to 5.0x.
  Grass follows it.
- **Objects distance** adds to the detail distance for rocks, props, bushes and some trees. Up to 3.0x.
- **Foliage distance** adds to it for the leaves and branches of trees and large plants. Up to 3.0x.
- **Streaming distance** is how far out the game loads detailed models and far tree lines. The tree line on the
  horizon gets fuller. It uses more video memory. Up to 2.0x. It has no effect while clutter is at 1.0x.
- **Model fade** is how long a model takes to blend into its next level of detail. A shorter fade makes the
  switch less noticeable.
- During loading screens, fast travel and respawns the game's own detail is used. Detail rises back to the
  settings in about 2 seconds after loading ends.
- Riding, the map and menus never lower the detail.
- During raven flights high above the ground, clutter and grass distance ease to 3.0x and return after landing.
- Above the game's detail, object records get memory of their own so geometry doesn't break. This uses about
  200 MB more video memory. SeparateObjectMemory=0 under [LevelOfDetail] shares the memory as the game does. It
  is meant for troubleshooting only.
- The game's object lists and pools are raised at start so high detail doesn't drop objects. In acvfidelity.ini,
  RaiseLimits=0 under [LevelOfDetail] keeps the game's own limits. It is meant for troubleshooting only.

**Ambient occlusion**

| Preset | Method | Bitmask thickness | Sunlight occlusion | Directions x steps | Max radius | Max distance | Falloff start |
|---|---|---|---|---|---|---|---|
| Game | Horizon-based | - | 0 | 2 x 5 | 128 px | 256 m | 0.50 |
| Fidelity I | Visibility bitmask | 0.45 m | 0.27 | 3 x 10 | 213 px | 512 m | 0.67 |
| Fidelity II | Visibility bitmask | 0.40 m | 0.32 | 4 x 20 | 299 px | 768 m | 0.83 |
| Fidelity III | Visibility bitmask | 0.35 m | 0.38 | 5 x 30 | 384 px | 1024 m | 1.00 |

Sample spread is 2.2 in Fidelity I and 1.8 in II and III. Far occluder fade is 0 in Fidelity I and II and 0.75 in
III. Bitmask thickness per distance is 0.70 in Fidelity I, 0.60 in II and 0.50 in III. Every Fidelity preset uses
Foliage thickness 0.5, Baked shade blend 0.75, Blur width 0.15, Blur normal edge 16, Min offset 1.3 px and Min
visibility 0.03. Strength and Radius stay at the game's values.

- **Strength** sets how dark the shade gets. It shows most in shade and indoors.
- **Radius** is how far from each pixel occlusion is looked for. Larger fills deep recesses but can add dark
  halos.
- **Method** picks how shade is found. Horizon-based is the game's own AO. Visibility bitmask lets light pass
  behind thin things such as grass and poles. They cast fewer halos.
- **Bitmask thickness** is how thick objects are taken to be with Visibility bitmask. Thinner lets light reach
  behind grass and thin plants. That gives fewer halos and slightly lighter shade. Thicker darkens more around
  everything. It is grayed out with Horizon-based.
- **Bitmask thickness per distance** makes things close to a pixel count as thinner: at most this many times their
  distance from it. Lower lets light into the dark cores of grass clumps and bushes. 0 turns it off. It is grayed
  out with Horizon-based.
- **Foliage thickness** makes grass, bushes and leaves count as thinner than other things, as a share of Bitmask
  thickness. Lower gives fewer dark halos around plants and lighter ground between them. 1 treats them like
  everything else. The indirect lighting uses it too. It is grayed out with Horizon-based.
- **Sunlight occlusion** lets AO dim sunlight where it is strong. It shows at plant bases and in gaps between
  stones. The game keeps AO out of sunlight.
- **Baked shade blend** combines AO with the material's own baked shade instead of keeping only the darker one.
  Cracks and gaps in stone and wood show more shade.
- **Blur width** is how much the AO is smoothed. Below the game's 1.0 the blur is lighter and keeps finer shade
  in fur, rope and stone. 0 turns it off and shows a grain up close.
- **Blur normal edge** stops the blur where the surface turns. Higher keeps small creases sharp.
- **Directions** and **Steps** set how many samples each pixel takes. More gives fuller and steadier shade.
  GPU time grows in proportion.
- **Sample spread** places more steps close to each pixel where contact shade forms. Lower keeps grass and
  twigs from leaving dark rings on the ground.
- **Max radius** limits how wide the search gets on screen up close.
- **Max distance** is how far away AO still shades. Up to 1024 m.
- **Falloff start** is the share of the radius where occluders begin to count less. Higher keeps more shade
  from nearby walls and objects.
- **Far occluder fade** makes occluders far behind a surface count less. It reduces the haze grass and leaves
  put on open ground and snow.
- **Min offset** keeps the first step off the pixel itself so surfaces don't shade themselves.
- **Min visibility** limits how dark shade can get. It prevents pitch black spots in tight gaps.

**Sky and ambient light**

| Preset | Bounce light day / night | Sky light day / night | Directional sky light |
|---|---|---|---|
| Game | 1.00 / 1.00 | 1.00 / 1.00 | 0 (off) |
| Fidelity I | 1.08 / 0.77 | 1.12 / 0.80 | 0.50 |
| Fidelity II | 1.12 / 0.70 | 1.20 / 0.75 | 0.50 |
| Fidelity III | 1.15 / 0.65 | 1.24 / 0.70 | 0.50 |

- **Bounce light (day)** and **Bounce light (night)** set the game's bounce light in shade. They blend at dusk and
  dawn together with the sky light. The presets lower it at night.
- **Sky light (day)** and **Sky light (night)** set the sky's light in shade. The add-on reads how bright the
  sky is and blends between the two at dusk and dawn.
- **Directional sky light** makes sky and bounce light come from where the surroundings are open rather than
  evenly. Surfaces facing an opening get more of it and those facing a wall get less. It needs the indirect
  lighting with 2 or more directions and is grayed out without it.

**Indirect lighting**

| Preset | Strength day / night | Radius | Directions x steps |
|---|---|---|---|
| Game | 0 (off) | - | - |
| Fidelity I | 2.80 / 3.60 | 2 m | 2 x 16 |
| Fidelity II | 2.30 / 3.00 | 3 m | 2 x 32 |
| Fidelity III | 2.00 / 2.60 | 4 m | 2 x 48 |

- **Strength (day)** is how strongly nearby surfaces light each other. It goes from 0.1 to 10. The Game preset
  turns it off. When it is on, it also takes over from the game's screen-space AO in shade. Both then use the same
  view of what blocks the light.
- **Strength (night)** is the same at night. It blends with the day value at dusk and dawn, together with the sky
  light. The presets use a higher value at night.
- **Radius** is how far a surface may be to light a spot. Larger costs more GPU time.
- **Directions** and **Steps** set how many samples each pixel takes. More gives steadier light and costs more
  GPU time.
- **Max radius** is how far each pixel searches on screen up close. 256 px in every preset. More finds nearby
  objects that block light, so shade near them gets darker.
- It uses the Bitmask thickness from the Ambient occlusion section, so both treat objects as equally thick.
- It works only with the Visibility bitmask AO method. With Horizon-based it is off and its settings are kept.
- The presets reach farther as they go up. Their strength is set so all three give about the same amount of
  light.

**Screen-space shadows**

| Preset | Contact shadows | Contact length | Distant shadows | Distant start | Distant thickness |
|---|---|---|---|---|---|
| Game | 0 (off) | - | 0 (off) | - | - |
| Fidelity I | 1.00 | 32 px | 1.00 | 60 m | 0.015 |
| Fidelity II | 1.00 | 60 px | 1.00 | 60 m | 0.015 |
| Fidelity III | 1.00 | 128 px | 1.00 | 60 m | 0.015 |

- **Contact shadows** are short sun shadows where things touch and on small details. The game's shadow maps are
  too coarse for them.
- **Contact length** is how far contact shadows reach, in pixels. Longer finds more but costs more GPU time.
- **Distant shadows** are sun shadows of far trees, buildings and terrain. Far away the shadow maps get coarse
  and leave small things out.
- **Distant start** is where distant shadows fade in. They are full at twice this distance. Nearer, the game's
  shadow maps are accurate and stay in charge.
- **Distant thickness** is how deep distant things are taken to be, per meter of their distance. Higher finds more
  shadow but also casts it behind thin things such as branches and poles.
- Surfaces that face away from the sun keep the game's shadows. Sunlight through leaves and cloth stays as it is.
- Pixels the game's shadow maps already shade fully are skipped. The image stays the same and it costs less.
- They only work from what is on screen. Things off screen or hidden behind others cast no shadow here. The
  game's shadow maps still cover those.

**Screen-space reflections (Surfaces)**

| Preset | Strength | Max roughness | Ray steps | Resolution |
|---|---|---|---|---|
| Game | 0 (the game's reflection) | - | - | - |
| Fidelity I | 0.60 | 0.55 | 48 | Half |
| Fidelity II | 0.80 | 0.70 | 64 | Three quarters |
| Fidelity III | 1.00 | 0.70 | 96 | Full |

Every Fidelity preset uses Ray spread 1.00, Brightness cap 128 and Specular occlusion 1.

- **Strength** is how much of the screen-space reflection replaces the game's reflection. 0 keeps the game's.
- **Max roughness** is the roughest surface that gets it. Rougher surfaces keep the game's reflection.
- **Ray steps** set how far and how finely each ray searches. More costs more GPU time.
- **Resolution** is the size the reflections are traced at. Three quarters and Full are sharper and cost more.
- **Ray spread** is how much of a rough surface's blur the rays cover. 1 is the full blur. Lower is sharper with
  less noise.
- **Brightness cap** limits how bright one reflected point can be. Higher keeps bright reflections, such as a sunlit
  doorway in a metal bowl. Too high can make single points sparkle.
- **Specular occlusion** darkens the game's reflections in directions nearby objects block. 0 keeps the game's. It
  needs Indirect lighting on and the Visibility bitmask AO method.

**Screen-space reflections (Water)**

| Preset | Smoothing | Water haze | Edge reach, top and bottom | Reflection angle | Steps | Hit refinement | Thickness | Far thickness | Jitter | Resolution | Smooth upscale | Softening |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| Game | 0.70 | 1.00 | 0.70 | 35° | 128 | 0 | 2.0 | 0.018 | 1.50 | Half | 0 | 0 |
| Fidelity I | 0.70 | 0 | 0.85 | 43° | 512 | 2 | 1.6 | 0.010 | 1.25 | Three quarters | 0.33 | 0.17 |
| Fidelity II | 0.70 | 0 | 0.85 | 52° | 1024 | 3 | 1.3 | 0.010 | 1.00 | Three quarters | 0.67 | 0.33 |
| Fidelity III | 0.70 | 0 | 0.85 | 60° | 4096 | 4 | 1.0 | 0.010 | 0.50 | Full | - | - |

Every Fidelity preset also uses Far reflection Ripples, Edge sharpness top and bottom 1.5, Noise spread 128,
Skip empty steps, Fill misses 1.00 and Sharp in motion. Every preset has Environment memory 60 s, Past view
lifetime 45 s, Environment update 0.50, Replace threshold color 0.50 and distance 0.25 and Past view spacing 10° and
1 m.

- **Smoothing** calms the water before it reflects. Higher reflects objects more clearly but shows fewer
  ripples and less glitter.
- **Intensity** is the brightness of the reflections. 1.00 is the game's.
- **Water haze** is how much light glows from inside the water. The game adds it at full strength. That turns
  far water milky. Lower lets the surface reflect more, as real water does at low angles. 1 is the game's.
- **Far reflection** keeps far water reflecting at low angles, where the game lets it fade. Ripples keeps each
  ripple's own shine. Flat treats the water as flat and evens out the ripples. Off is the game's.
- **Edge reach, top and bottom** is how close to the top and bottom of the screen reflections reach before
  fading. Higher shows more of tall things in the water, such as trees and masts.
- **Edge reach, sides** is the same for the left and right edges.
- **Edge sharpness** is how quickly reflections fade at those edges. Higher is a shorter and harder fade.
- **Reflection angle** is how steeply the camera can look down before reflections fade out. The game fades them
  between 25 and 35 degrees.
- **Steps** are the samples along each ray. More gives crisper reflections of thin things. GPU time grows in
  proportion.
- **Hit refinement** checks the depth a few more times to find the exact point a ray hits.
- **Thickness** is how deep behind a surface a ray still counts as a hit. Higher fills holes in reflections.
  More steps need less of it.
- **Far thickness** is the same for rays that travel far. Lower finds reflections on far water.
- **Jitter** turns banding into fine noise that the game's anti-aliasing smooths. More steps need less of it.
- **Noise spread** spreads that noise more finely over the pixels.
- **Skip empty steps** skips the steps along each ray that cannot hit anything. A depth pyramid of the water
  proves them empty. The image stays the same. It saves the most with many steps. At the game's 128 steps it
  costs a little more.
- **Fill misses** gives the rays the steps miss a second search over that depth pyramid. They take the first
  surface they pass behind. Far reflections show fewer gaps. Reflections the steps find stay the same. The value
  is the thickness in reflection pixels. It needs Skip empty steps.
- **Resolution** is the size the reflections are traced at. Half is the game's. Three quarters and Full give
  sharper reflections and cost more GPU time. Full uses the game's own full-resolution path.
- **Sharp in motion** keeps reflections from trailing during camera motion. While the camera moves each frame
  shows only its own reflection.
- **Smooth upscale** reads the reflection with a smooth filter instead of the game's plain one. It removes the
  steps along reflected edges. It is not used at full resolution.
- **Softening** blends each reflection pixel with its neighbors. It hides what is left of the blocky look at
  some sharpness. It is not used at full resolution.
- **Environment fallback** fills water reflections that leave the screen. Map uses what the camera saw there
  before. Map + past views also searches earlier views of the scene, which fills near shores and bridges. Fidelity
  I and II use Map, Fidelity III Map + past views. Without it those parts show the game's sky reflection. It needs
  Skip empty steps. Off is the game's. The settings below are grayed out while it is off.
- **Environment memory** is how long the fallback remembers what is out of view, in seconds. Its confidence in
  what it saw there halves over this time. Lower clears old content sooner.
- **Past view lifetime** is how long a past view is used, in seconds. It fades out over the last two thirds.
  Shorter forgets people and boats that moved sooner. Only with Map + past views.
- **Environment update** is how much of what the screen shows now goes into the fallback each frame. Higher
  clears old content faster. Lower is steadier on rippling water.
- **Replace threshold, color** and **Replace threshold, distance** are how much a spot's color or distance must
  change for the new view to replace the stored one at once instead of blending in. Lower clears moving things
  faster. 0 turns that check off.
- **Past view spacing, angle** and **Past view spacing, distance** are how far the camera turns or moves before a
  new past view is kept. Lower keeps newer views. The 6 kept views then cover less of the surroundings. Only with
  Map + past views.

All settings are saved in `acvfidelity.ini` next to `ACValhalla.exe`. The file is created on the first start.

## Performance

Measured at 1920x1200 on an RTX 3070 Ti. At 4K the cost is about four times higher. Upscaling such as DLSS
renders at a lower resolution and costs less.

- **Level of detail** costs some frame rate. It depends on how much of the world is in view.
- **Ambient occlusion** took 0.13 ms at Game.
- **Screen-space reflections (Surfaces)** took 0.49 ms at Fidelity I and 0.94 ms at Fidelity III. Fidelity II
  traces at three quarters and Fidelity III at full resolution.
- **Screen-space reflections (Water)** took 0.10 to 0.19 ms at Game. The depth pyramid for Skip empty steps
  takes about 0.07 ms at full resolution. Fill misses adds 0.10 to 0.21 ms. The cost grows with the water on
  screen.
- **Environment fallback** with past views at Fidelity III added about 2 to 5 ms in 0.9.0. 0.9.1 does about half
  that work. It costs more the more the camera has looked around.
- **Directional sky light** added 0.25 ms at Fidelity III on captured 1920x1080 frames.

## Good to know

- It works well with [ACV DLSS](https://www.nexusmods.com/assassinscreedvalhalla/mods/428).
- ACV Fidelity writes `acvfidelity.log` next to `ACValhalla.exe`. It starts fresh each time the game starts.
  Attach it together with `acvfidelity.ini` when you report a problem.
- For a detailed log, set `Debug=1` under `[Diagnostics]` in `acvfidelity.ini`.
- When video memory is 95% full or more, the window's status line says so. The game then streams from system
  memory and can stutter. Lower the distances in Level of detail.
- ReShade's **Generic Depth** add-on can crash the game on a fast travel or a loading screen. ACV Fidelity
  doesn't need it. Turn it off in the **Add-ons** tab unless an effect you use needs ReShade's depth. If it
  stays on, ACV Fidelity sets `DepthCopyBeforeClears=2` under `[DEPTH]` in `ReShade.ini` to stop the crash.

## Building

Visual Studio 2022 and CMake. Clone the dependencies into `deps` first from the repository root:

```
git clone --depth 1 --branch v6.8.0 https://github.com/crosire/reshade.git deps\reshade
```

ReShade passes its own ImGui functions to add-ons, so the ImGui commit has to match the one ReShade pins. For
v6.8.0 it's `3912b3d9a9c1b3f17431aebafd86d2f40ee6e59c`:

```
git clone https://github.com/ocornut/imgui.git deps\imgui
```
```
git -C deps\imgui checkout 3912b3d9a9c1b3f17431aebafd86d2f40ee6e59c
```

Then:

```
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
```
```
cmake --build build --config Release
```

Output: `build\Release\acvfidelity.addon64`. The default `acvfidelity.ini` is built into the add-on from the
repository's copy.

## Acknowledgements

The location and values of the game's LOD factor come from the
[Valhalla LOD Fix](https://www.nexusmods.com/assassinscreedvalhalla/mods/368). I set the 2.5x maximum from my
own stability testing at different values.

Ambient occlusion's Sample spread, Min offset, Min visibility and Far occluder fade follow ideas from
Intel's [XeGTAO](https://github.com/GameTechDev/XeGTAO) and BaBa's
[XeGTAO for ReShade](https://github.com/BarbatosAWLS/Reshade-Shaders/blob/main/Shaders/BaBa_XeGTAO.fx).

The visibility bitmask in Ambient occlusion and the Indirect lighting follow the paper
[Screen Space Indirect Lighting with Visibility Bitmask](https://arxiv.org/abs/2301.11376).

## Third-party licenses

- [ReShade](https://github.com/crosire/reshade), BSD 3-Clause, copyright Patrick Mours. The add-on is built
  against its add-on API headers.
- [Dear ImGui](https://github.com/ocornut/imgui), MIT, copyright Omar Cornut.
- [Bend Studio's screen-space shadows](https://www.bendstudio.com/blog/inside-bend-screen-space-shadows/), Apache 2.0,
  copyright Sony Interactive Entertainment. The contact shadows are derived from it.

## Development note

AI assistance was used during development. It helped review code, find bugs,
refine the implementation and write documentation. All changes were reviewed
and tested before being included.

This is not a mere "vibe-coded" mod. I spent countless hours and days on it.
I captured and disassembled the game's shaders to find its ambient occlusion,
reflection and lighting passes and the values that control them. I traced
where the game splits its level of detail into categories. I measured
the cost of every setting. And I tested every change in game many times over
before keeping it.

## License

MIT
