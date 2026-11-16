**English** · [Русский](README.ru.md)

# Player skins

A skin is a declarative description of the body, the screen and the
controls. It does not affect emulation and never executes arbitrary code.

## Structure

```
skins/
└── my-skin/
    ├── skin.json
    ├── body.webp
    ├── glass.webp
    └── ...
```

## Minimal skin

```json
{
  "schema": 1,
  "name": "My Skin",
  "canvas": { "width": 480, "height": 800 },
  "screen": { "x": 176, "y": 240, "width": 128, "height": 160, "scale": 2 },
  "layers": [
    { "id": "body", "type": "rect", "rect": [96, 120, 288, 560], "fill": "#1b1f27" },
    { "id": "screen", "type": "screen" }
  ],
  "controls": [
    { "id": "touch", "type": "touch", "rect": [176, 240, 256, 320], "action": { "type": "touch" } }
  ]
}
```

## Rules

- Coordinates are in `canvas` pixels.
- The screen is always rendered without smoothing.
- `scale` is an integer.
- `rotation` is 0/90/180/270.
- Asset references are relative only, no `..`.
- Validation errors are shown in the "Skin" panel.

## Example

[`example/skin.json`](example/skin.json) — a minimal body with no external
assets.

## Plans

- hot reload;
- skin editor;
- SVG import;
- power on/off animations;
- several skins per device profile.
