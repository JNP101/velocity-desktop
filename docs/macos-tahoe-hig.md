# macOS 26 Tahoe — Apple HIG Reference for Velocity OS

Official Apple Human Interface Guidelines reference applied across Velocity OS (`libsphere`, `velocity-shell`, `velocity-compositor`).

## 1. Liquid Glass & Layer Hierarchy
- **Functional Layer Only:** Liquid Glass (`r.glass()`) belongs to floating navigation and control surfaces (Dock, Menu Bar, Control Center, Popovers, Toolbars, Desktop Widgets).
- **Avoid Glass-on-Glass:** Content layers (lists, documents, editor backgrounds) use solid/standard surfaces so controls float cleanly above them.
- **Borderless Specular Rim:** Outer dark borders are omitted in favor of a subtle top-lit `rimGradient`.

## 2. Concentric Corner Radius
- Nested surfaces follow `innerRadius = outerRadius - padding`:
  - Window frame (`kWinR = 26`), sidebar inset (`kSideInset = 8`) → floating sidebar **`18px`**.
  - Menu/popover (`kMenuR = 18`), padding (`kMenuPad = 6`) → item highlight **`12px`**.
  - SSD/XWayland frames (`kRadius = 18`) rounded at all 4 corners (`deco.cpp` + `screenshot.cpp`).

## 3. Physics-Based Springs & Motion
- Shared header: `src/sphere/motion.h` (`spring(response: 0.55, dampingFraction: 0.825)` default).
- Controls and menus use brief, crisp springs (menu fade-in `45ms`), elastic Liquid Stretch toggles, and respect `Reduce Motion`.

## 4. Direct-Touch Tactile Feedback & Spatial Continuity
- Tactile press feedback on Control Center modules and Dock icons.
- 3-finger horizontal swipe switches Desktop Spaces (natural MacBook direction); vertical swipe toggles Mission Control.
- Lineup (Stage Manager 3D) supports direct touch-tap switching.
