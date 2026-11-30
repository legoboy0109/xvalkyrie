# Compatibility

How far each title that was tried gets when it is started. The ID is the title ID the
launcher shows next to the name.

| State        | Meaning                                                                  |
| ------------ | ------------------------------------------------------------------------ |
| **Playable** | Can be played from start to end without problems that stop it            |
| **In-game**  | Gets into gameplay, with problems that keep it from being played through |
| **Menu**     | Reaches its main menu or title screen with the right picture             |
| **Intro**    | Shows its logos, loading or first screens, and gets no further           |
| **Boots**    | Starts and runs, with no picture or a wrong one                          |
| **Nothing**  | Ends with an error before it shows anything                              |
| **Untested** | In the library, not run yet                                              |

States come from short runs (under a minute, nobody at the gamepad), so a title may get
further than its state says. Logs of a run are in `%APPDATA%\xvalkyrie\logs`.

## Xbox One

<!-- compat:durango:begin -->
| Title                                     | ID         | State        | Notes                                                                                                                                                                        |
| ----------------------------------------- | ---------- | ------------ | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| DRAGON BALL FighterZ                      | `00F385F6` | **Playable** | Unreal Engine 4. Plays from the 3D "FighterZ Lobby" hub into matches with audio, saves, and UI (`CreateDerivedGraphicsPipelineStateX` & `GetUserById` fixed)                 |
| Forza Motorsport 6 Demo                   | `132D50F5` | **Menu**     | Direct3D 11.X. Intro video plays with the right colors (green tint fixed); reaches menu with striped background textures                                                     |
| Minecraft: Xbox One Edition               | `149E11AE` | **Menu**     | Direct3D 11.X. Both legacy Xbox One Edition builds work properly with the right picture                                                                                      |
| Terraria                                  | `1738CA2A` | **Playable** | Main menu and character selection with the right picture; writes its save                                                                                                    |
| Puyo Puyo Champions                       | `62B3A350` | **Menu**     | Direct3D 11.X. Main menu and mode transitions work without crashing (`1024x2610` BC3 aligned); occasional sprite flicker                                                     |
| Crash Bandicoot N. Sane Trilogy           | `044D0F74` | **Playable** | Intro video, 3D cutscenes, full 3D trilogy hub, button icons, audio, controls, and gameplay render with the right colors                                                     |
| Mega Man 11                               | `1F337CFB` | **Menu**     | Direct3D 11.X. Reaches main menu and boss select, with rapid texture flicker on startup; no audio, drops to ~0.1 FPS on boss info                                            |
| Overcooked                                | `145207D1` | **Menu**     | Unity. 3D kitchen and recipe-book menu ("Press A to Join") with shadows, audio, gamepad input, and connected storage                                                         |
| Rock Band 4                               | `2DBB840F` | **Boots**    | Direct3D 11.X. Presents frames and reads the gamepad; stays on a black screen                                                                                                |
| SPACE JAM: A NEW LEGACY - THE GAME        | `622B018E` | **Playable** | GDK title on Direct3D 12. Plays with the right picture                                                                                                                       |
| LEGO CITY UNDERCOVER                      | `27D78EC2` | **Menu**     | Main menu, reads the gamepad; textures flicker during loading and on the menu, and the 3D scene behind it is black                                                           |
| Minecraft (Bedrock)                       | `6CFA0C1E` | **Menu**     | Direct3D 12. Starts on a black menu with visible buttons while the panorama background and remaining assets load slowly (~8 FPS)                                             |
| Puyo Puyo Tetris 2                        | `6AA460A3` | **Menu**     | Direct3D 12. Main menu with the right picture; reads the gamepad                                                                                                             |
| Rocket League                             | `214E91AC` | **Intro**    | Unreal Engine 3. 3D beach intro renders intact (`r18_rocketleague_52s.png`) and pressing A signs in without crashing (`GetSocialRelationshipsAsync` fixed); UI still missing |
| 1001 Spikes                               | `6B2E4F1B` | **Playable** | Plays, with the right picture; reads the gamepad                                                                                                                             |
| 7 Days to Die                             | `039D30F6` | **Menu**     | Unity. Clean intro and interactive main menu ("Join Game / New Game / Options") at 1080p                                                                                     |
| A KING'S TALE: FINAL FANTASY XV           | `05401907` | **Playable** | Direct3D 11.X. Plays with the right picture, audio, and gamepad input                                                                                                        |
| Cyberpunk 2077                            | `0D42AD14` | **Nothing**  | Launcher package (`cpLauncher.exe`) starts CoreApplication, then stops with missing `engine/` and `r6/` data archives                                                        |
| Dance Central Spotlight                   | `295F3C44` | **Intro**    | First kits. Stuck in a recurring pause/controller prompt before the main menu that reappears when dismissed                                                                  |
| DARK SOULS: REMASTERED NETWORK TEST VER.  | `27EDC966` | **Menu**     |                                                                                                                                                                              |
| FIFA 15                                   | `64B02253` | **Intro**    | First kits. Flashes the main menu briefly after loading, then goes blank and softlocks                                                                                       |
| FRU                                       | `3C646A12` | **Intro**    | Unity. Initial loading screen is graphically glitched and does not advance (Kinect title)                                                                                    |
| FUSER Demo                                | `61BEB2FD` | **Boots**    | Unreal Engine 4 on Direct3D 12. Initializes FMOD/XAudio2/WASAPI audio and presents frames continuously on a black screen                                                     |
| Just Dance 2020                           | `13E02891` | **Menu**     | Direct3D 11.X. Black intro after loading; reaches menu with missing button glyphs and does not respond to gamepad input                                                      |
| Minecraft Story Mode                      | `781521BD` | **Menu**     | Direct3D 11.X. Title screen, DLC check, and interactive 3D main menu ("Play / Episodes") render (dimmed gamma, no audio)                                                     |
| Peggle 2                                  | `32966611` | **Playable** | Launch kit, Direct3D 11. Plays, with the right picture                                                                                                                       |
| Pixel Piracy                              | `30D1E0F7` | **Menu**     | Unity. Animated title and main menu ("Press A to start") with pirates, water, audio, and gamepad input                                                                       |
| Project Spark                             | `60D19E14` | **Playable** | Playable with minor glitches (some features want fuller online/network emulation)                                                                                            |
| Promenade (Demo)                          | `6DBB4B4C` | **Boots**    | GDK title on Direct3D 12. Initializes FMOD audio, XGameSave, and uploads textures without pipeline or guest faults; window stays blank                                       |
| Rayman Legends                            | `27BDEA18` | **Playable** | Launch kit, Direct3D 11. Playable at 60 FPS with intro/cutscene audio; real-time gameplay lacks BGM/SFX                                                                      |
| Saints Row Boss Factory                   | `65D9BC13` | **Nothing**  | GDK title on Direct3D 12. Faults while it waits for its files, before its device                                                                                             |
| Seasons after Fall                        | `30AD5A99` | **Menu**     | Unity. Illustrated intro and main menu at 1080p                                                                                                                              |
| Shadow of the Tomb Raider                 | `36773C0D` | **Boots**    | Direct3D 11.X. Creates device and swap chains, translates/stubs console shaders, and presents frames on a black screen                                                       |
| Slender - The Arrival                     | `458E04D7` | **Playable** | Unity. Plays from its opening on                                                                                                                                             |
| SONIC FORCES                              | `07B5597E` | **Playable** | Plays well; the in-game HUD is glitched with alpha/blending issues                                                                                                           |
| Infinity Blade Saga                       | `6346E6A1` | **Boots**    | Unreal Engine 3. Presents 1 frame with partial intro audio, then faults (`Fetch4PCF` global shader missing / `image+0x145e38`)                                               |
| Plants vs. Zombies Garden Warfare         | `334CB9F9` | **Menu**     | Direct3D 11.X. Loading screen is right; welcome screen glitches black and the 3D background behind the main menu is black (regression after `15ae175`)                       |
| Sonic Mania                               | `34BA1DE0` | **Playable** |                                                                                                                                                                              |
| Stardew Valley                            | `1240B5DA` | **Menu**     | Direct3D 11.X. Animated title screen ("Press A to Start") at 1080p with XAudio2 audio, gamepad input, and connected storage                                                  |
| Titanfall                                 | `4D046B58` | **Boots**    | First kits, Source engine. Flashing color glitches on boot and goes no further                                                                                               |
| Trackmania                                | `700107ED` | **Menu**     | GDK title on Direct3D 12. Intro video and title screen with SRV range overlap and dynamic-resolution `PresentX` fixed                                                        |
| UNDERTALE                                 | `62F67ADD` | **Playable** | Plays from its opening on, with the right picture                                                                                                                            |
| Halo Wars: Definitive Edition Closed Beta | `1A77B741` | **Menu**     | Direct3D 11.X. Intro splash and animated main menu render with WASAPI/XAudio2 audio, gamepad input, and connected storage                                                    |
| Mirror's Edge™ Catalyst                   | `6CBA2518` | **Boots**    | ERA Direct3D 12.X. Creates D3D12 device and swap chain, initializes XAudio2 and connected storage, and presents frames (white screen)                                        |
<!-- compat:durango:end -->

## Xbox Series X|S

<!-- compat:scarlett:begin -->
| Title                                             | ID         | State        | Notes                                                                                                                                |
| ------------------------------------------------- | ---------- | ------------ | ------------------------------------------------------------------------------------------------------------------------------------ |
| Minecraft Preview                                 | `639AA8DD` | **Playable** | Plays at low framerate; menu starts black with visible buttons while the 3D panorama and assets take time to load                    |
| Unicorn Overlord                                  | `6897AC80` | **Playable** |                                                                                                                                      |
| Fortnite                                          | `0FF4B5BD` | **Intro**    | Unreal Engine. Regression: crashes during intro (previously reached the "connecting" loading screen)                                 |
| Psychonauts 2                                     | `68076383` | **Intro**    | Unreal Engine 4. First frames, then the host drops the Direct3D 12 device                                                            |
| XDefiant                                          | `799B973E` | **Boots**    | Sustains `PresentX` without dropping the Direct3D 12 device; 2,039 of its 2,040 shaders translate; picture is black                  |
| Concept Destruction                               | `72A634A4` | **In-game**  | Unity. Gets into gameplay with intact 3D geometry; 2D and surface textures are corrupted                                             |
| Dynacat                                           | `6322C08F` | **Menu**     | GDK title on Direct3D 12. Main menu, save-slot selection, and loading screen render with XAudio2 audio, XGameSave, and gamepad input |
| The Matrix Awakens: An Unreal Engine 5 Experience | `7D3CD3FE` | **Boots**    |                                                                                                                                      |
<!-- compat:scarlett:end -->

The 40 public GDK samples that build for Series all draw their picture; they are samples, not
games, and are not listed.

## Reporting a title

Open an issue with the title's name and ID, the version of XValkyrie, and the log of the run.
Say what is on screen when it stops.
