## More Save Slots 1.1.3

- Added support for the Native renderer of Vodka Continued 1.1.4 and later. Vodka itself needs no changes.
- With the Native renderer, save data from script mods that use VISE save records is now kept on every page.
- The log now shows how much of Vodka's 256 MiB save quota all pages use together.
- Tested in game with an unmodified build of Vodka Continued 1.1.6-beta.1 (Native and Legacy renderers, VISE 1.2.5): saving, loading, deleting and switching pages.
- Vodka Continued 1.1.4 and 1.1.5 use the same save code. 1.1.3 passed automated tests against both, but was not played on them.
- The Legacy renderer and earlier Vodka versions are still supported, using the same method as 1.1.2. There, data that script mods store through VISE is kept only on page 1 and in the autosave.

**Do not use More Save Slots 1.1.2 with the Native renderer.** Vodka Continued 1.1.4 to 1.1.6-beta.1 do not start with it, and Vodka's upcoming release replaces its save hooks, which would leave the extra pages unprotected.

**Updating from 1.1.1 or 1.1.2:** Close the game and replace `plugins/MoreSaveSlots.asi`. Your saves and settings are kept.

**Updating from 1.0.0:** Also remove `mods/MoreSaveSlots.dll` and `plugins/MoreSaveSlotsUI.asi` to avoid conflicts.

[View the ZIP report on VirusTotal](https://www.virustotal.com/gui/file/b35483862793defa005393310e403d1118c3e94f8b8cb3caf804282430e4032f)
