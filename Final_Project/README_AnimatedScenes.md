# ECE/CS 285 Final Project: the Final Project kit

This kit holds two shots from open movies from Blender, which you render
in Part 1 of the final project, and the scene `GlassTorus` for Part 2. The documents of the final project are
on Canvas. Read them first:

- `FinalProject_HighQualityRendering.pdf` is the handout of the final
  project. It says what to do, what to hand in, and how it is graded.
- `FinalProject_SuggestedWorkflow.pdf` is the Suggested Workflow for
  both parts. It says how to install the kit, what to add to your
  renderer, and how to render and denoise the shots, with every command.
- `FinalProject_ExtensionSheets.pdf` has one page on each extension of
  the menu of Part 2.
- `FinalProject_TechnicalHandouts.zip` holds the five technical
  handouts of Part 2.

## The files of this zip

- `scenes/3_Kajiya/5_AnimatedScenes/AnimatedScenes.cpp` is the scene file
  of the two shots, `Agent327Pinned` and `SpriteFrightSnail`.
- `reference_renders/3_Kajiya/5_AnimatedScenes/` holds the reference
  images of the two first frames and of their guides.
- `scenes/3_Kajiya/6_FinalProject/GlassTorus.cpp` is the scene of the
  path guiding extension, a torus inside a block of glass (sheet 33).
  Its sky is `textures/env/torus_sky.pfm`.
- `reference_renders/4_FinalProject/` holds images of seven extensions
  of Part 2, one folder each, numbered by its sheet. Sheets 20 and 33
  render scenes you have (`Caustics`, `FunWithRefraction`, `GlassTorus`).
  The others show the effect in a scene of ours.
- `tools/denoise.py` denoises a folder of frames.
- `tools/compare.py` replaces your copy. This version knows the new
  scenes.

## The other downloads

The two shots are `animated_pinned.zip` and `animated_snail.zip`. The
denoiser is one zip for your system, `denoiser_windows.zip`,
`denoiser_linux.zip`, `denoiser_macos_arm64.zip`, or
`denoiser_macos_x86_64.zip`. Unzip all of them at the root of your
project, as step 1 of the Suggested Workflow says.
