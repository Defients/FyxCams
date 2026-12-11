# INTEN I — THE ORIGINAL IMPULSE

FyxCams is the inaugural implementation of the INTEN visual language.

**Defiance by design. Nothing without intent.**

## Semantic palette

| Token | Hex | Role |
| --- | --- | --- |
| Blackheart | `#100D0F` | Main canvas and preview standby |
| Rebel Red | `#C31D38` | Primary, decisive actions |
| Bloodglass | `#430C19` | Header, selected and pressed surfaces |
| Relic Gold | `#BFA06A` | Seams, structural accents, instrument labels |
| Gilded Flare | `#F2D89B` | Focus and limited highlights |
| Ghost Ivory | `#FFF3E9` | Primary readable text |
| Rogue Pink | `#FF548F` | Active/running indicators and ignition accents |

Additional neutral surfaces, text and error colors belong to the same token
set. Blackheart and its derivatives dominate; crimson identifies intent.
Gold is structural rather than ornamental. Pink is reserved for meaningful
state. Do not tint or otherwise decorate the video pixels.

## Surface materials

Materials are assigned by location and semantic role, not applied as a
global overlay:

| Surface | Material |
| --- | --- |
| Blackheart workspace and footer | Soft, low-contrast obsidian diffusion |
| Panel chassis, camera cards and secondary buttons | Soft matte graphite with diffuse texture |
| Bloodglass banner | Polished crimson glass with a broad diagonal sheen |
| Selected/held camera cards and active surfaces | Tinted glass with restrained local highlights |
| Rebel Red primary buttons | Directional enamel with a recessed lower edge |
| Relic Gold structural accents | Brushed metal; text and focus outlines remain solid |
| Preview/video, source thumbnails, native edit fields and status glyphs | Clean, untextured pixels for fidelity and readability |

The texture tiles and banner are deterministic, cached native GDI resources;
no texture asset dependency, idle animation loop or GPU effect is added.
They are drawn only during existing paint operations.

## Native presentation

- `src/controller/src/inten_theme.hpp` holds the palette, DPI conversion,
  typography, clipped geometry, border/caption and control-state drawing.
- `src/controller/src/controller_layout.inl` owns the controller layout and
  workspace paint. The camera bank, viewfinder and inspector respond to
  window size and use logical dimensions.
- Source browser tiles, tooltip, section hierarchy and disclosure button use
  the same component rules. Vertical scrolling accommodates long source lists.
- The main window, taskbar and tray use the same multiresolution FYX Optical
  icon in `src/controller/resources/fyx-optical.ico`, derived from Deffy's
  interlocked F/Y/X lens artwork without recoloring the mark.
- The notification-area menu uses a Bloodglass header, a Relic Gold seam
  and graphite action rows. Its header shows the selected camera and current
  status. Keyboard navigation and shortcuts use native menu handling, and
  Windows contrast themes use system menu colors.
- Windows-provided controls retain their command IDs, input semantics,
  keyboard focus and accessibility roles. Caption controls and system menus
  remain native. The system menu offers explicit Exit while the close button
  retains close-to-tray behavior. Native semantic states have custom visual treatments.
- Segoe UI/Segoe UI Black and Consolas are OS-provided; no font, framework,
  web runtime or GPU effects dependency is introduced.
- No ornamental animation timer or additional capture loop. Controller
  camera status repaints when the process/selection state changes; existing
  preview cadence remains unchanged.

## Scope boundary

INTEN concerns presentation, not transport, Media Foundation registration,
device naming rules, capture scaling, configuration schema or process
ownership. The product-facing title is **FyxCams**, while binary names use **FyxCams**. Existing data paths, COM CLSID and stop-event names remain unchanged for compatibility.

## Verification

Run the repository Debug and Release builds and CTest. Check an empty bank,
an existing populated bank, source selection, preview start/stop, window
resize, keyboard focus, and the scrollable source browser. Test registered
camera start/stop separately when validating the capture backend; the skin
does not require reinstalling the media source or creating a virtual camera.
