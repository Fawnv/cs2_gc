# CSForge mod page

Static catalogue for a CSForge index. Put `index.json` and the mod zips next to
`index.html`, or render server-side pages with:

    python tools/csforge.py site --index dist/index.json --out webe/csforge

`index.html` fetches `index.json` and shows the mod list; a mod page is the
`#mod/<id>` hash route with versions, dependencies, conflicts, checksums and
download links.

The in-game Mods tab can still install a local zip (`Install mod…`). Updating
from an index inside the game is tracked in the roadmap.
