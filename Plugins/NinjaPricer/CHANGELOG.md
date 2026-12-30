# Changelog

## 1.1.3

- Built with the plugin SDK headers of POEFixer 438. Nothing changes in what the plugin does.

## 1.1.2

- A dropped stack or unique that could not be read at once gets its right price a moment later instead of keeping a wrong one or none.
- No old prices over the stash or the backpack after a pause.
- Opening the Debug tab no longer lowers the frame rate on a full map.
- Hiding the menu while a hotkey button waits no longer disables the hotkey of the Runeshape window.
- Settings survive a PC crash and a settings file that is damaged or held by another program.

## 1.1.1

- Ninja Pricer no longer slows the overlay down when a large stash tab or the backpack is priced, or in a map full of dropped items, and POEFixer no longer turns it off by itself for that reason ("Turned off because it slowed the overlay down"). Prices in the stash, the backpack, shops and reward chests are drawn without reading the game for every item on every frame.
- When everything must be priced again (a new area, a price update, a custom price saved) or a tab full of new items opens, the prices appear over a few frames instead of in one long frame. New item icons load a couple per frame.
- In a map with many dropped items, the items nearest to you are priced first.
- If drawing still takes too long on a PC, the plugin checks less often until it is fast again, and writes one line about it to the log (**Copy log**) at most once a minute, so support can see what was slow.

## 1.1.0

- Prices are shown in the item window a chest opens, such as the War Spoils reward chest where you take one of the items. The switch is **Reward chests** on the Overlay Toggles tab, on by default. Needs POEFixer 415 or later.

## 1.0.9

- Prices are shown in NPC shops, the "Buy or Sell" window: town vendors and the vendors met in maps such as Moment of Zen, Guidance on the Peaks and Hushed Sanctuary. The switch is **NPC shops** on the Overlay Toggles tab, on by default. Needs POEFixer 392 or later.

## 1.0.8

- Built with the current plugin SDK headers (desktop 398: Path of Exile 2 1.0). Nothing changes in what the plugin does.

## 1.0.7

- Built with the current plugin SDK headers (desktop 396: the Well of Souls offers; desktop 395: merchant tab listings and item granted skills). Nothing changes in what the plugin does.

## 1.0.6

- The Data Source tab no longer warns that the game must be in English: prices work in every game language (since 1.0.3).
- The inventory and stash price toggles no longer carry the "may affect FPS" note.

## 1.0.5

- The hold hotkey (Overlay Toggles tab) has a mode: **Hold to hide** (as before: prices and the Runeshape window disappear while the key is held) or **Hold to show** (they stay hidden and appear only while the key is held). Without a hotkey the mode does nothing; settings saved by an older version keep Hold to hide.
- Hotkeys look like the other plugin settings: the key on a button you click to change it, a quiet Clear beside it. The key code is no longer shown. Keyboard keys carry the plugin kit's English names, as in the other plugins (the arrow keys, Insert, Delete, Home, End, Page Up / Down and Num Lock showed as numpad keys or Pause before); punctuation keys show the character your keyboard layout puts on them (Ü, Ж, ...). A key the plugin cannot name is not bound.
- While a hotkey waits for a key, a left click elsewhere cancels, as Esc does; the left mouse button is never bound (one bound by an older version keeps working).
- The Runeshape window's show/hide hotkey also works while the hold hotkey hides the overlay.
- In a narrow settings tab or with a large font the hotkey rows put their controls under their labels instead of past the tab's edge.

## 1.0.4

- Built with the current plugin SDK: a controller that is not XInput reports no port (-1) even when ready.

## 1.0.3

- Follows the program language (ten languages).
- Hotkey names show correctly with a non-English keyboard layout.
- Prices work in every game language: items in the inventory, the stash and on the ground are priced by the item itself, not by the name the game shows (POEFixer 371 and later; an older POEFixer prices by name as before).
- The Runeshape Combinations panel is found, and its reward quantities read, in every game language.
- The selected display currency is not priced on itself in a non-English game either, also in the Runeshape Combinations panel.
- The combination weights in the Runeshape Combinations panel appear in every game language: a row is matched to its reward by quantity, recipe size and price when the game shows the reward's name in another language.
- The Runeshape tooltip in Traditional Chinese uses the game's word for remnant, and the Debug panel keeps the SDK field name Zone in every language.

## 1.0.2

- Works with the separate menu window (POEFixer 366): the host hands the plugin the right drawing context for its settings tab and for its overlay.
- The Runeshape window now has the POEFixer gear menu (POEFixer 366): lock it, take it out of the game onto any screen, reset its position or close it; its place is remembered separately in and out of the game.
- Out of the game the Runeshape window does not hide on mouse hover (hide on hover applies in game only).

## 1.0.1

- Rebuilt with the updated plugin SDK headers (POEFixer 365 adds optional calls for UI control names, stash objects and tabs, wider entity scans and the host automation flag). No change in what the plugin does.

## 1.0.0

- First versioned release.
