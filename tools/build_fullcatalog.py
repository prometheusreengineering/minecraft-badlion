#!/usr/bin/env python3
"""Build fullcatalog.json (the agent's full render catalog) from the game's own
blc/cosmetics/cosmetics.json.

Badlion's getStoreItems API returns only the currently-purchasable subset of
cosmetics (~421). The client, however, ships models and textures for every
cosmetic it can render in sharded data*.jar bundles under
  %APPDATA%\\.minecraft\\assets\\blclient\\objects\\
and lists them all in blc/cosmetics/cosmetics.json (~1470 unique ids). This
script turns that list into an API-shaped catalog the unlock agent can merge, so
all renderable cosmetics (premium cloaks, glowing eyes, every nametag icon, ...)
become equippable locally.

Only cosmetic types proven to be valid API enum values are emitted; a single
unknown enum could make the game reject the whole getAvailableCosmetics parse.
Unverified types (BOOTS, NOSE, BELT, PROJECTILE, ARM_BAND, PLAYER_PET) are
skipped until confirmed.

Two files are written next to each other:
  - fullcatalog.json : getAvailableCosmetics shape (what the player "owns").
  - fullstore.json   : getStoreItems shape. The client only applies a
    cosmetic's stored settings (colour, nametag, ...) for items it has
    REGISTERED from getStoreItems; items that appear only in
    getAvailableCosmetics render but keep default settings. So the same
    items must be injected into getStoreItems too.

Usage:
  # extract the list from a data jar first, e.g.:
  #   jar xf dataN.jar blc/cosmetics/cosmetics.json   (or unzip -j)
  python build_fullcatalog.py <cosmetics.json> <out fullcatalog.json>
  # fullstore.json is written alongside the out path.
"""
import json, sys, os

# Types returned by the live API, or referenced as net.badlion.a.aMD constants
# in the nametag renderer (aBT). Everything here is known-good.
SAFE = {
    "WINGS", "BANDANA", "SHIELD", "CAPE", "PET", "SWORD", "HAT", "SPRAY", "BOW",
    "EYES", "MOUTH", "TAIL", "MASK", "EARS", "NECK", "BACK", "AURA",
    "INSIDER_NAMETAG_ICON", "INSIDER_NAMETAG_BORDER", "BLC_NAMETAG_ICON",
}


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        sys.exit(2)
    src, out = sys.argv[1], sys.argv[2]
    d = json.load(open(src, encoding="utf-8", errors="replace"))
    rc = d["registeredCosmetics"]
    items, store, skipped = [], [], {}
    pid = 900000  # synthetic product_id base, above Badlion's real range
    for t, lst in rc.items():
        if not isinstance(lst, list):
            continue
        if t not in SAFE:
            skipped[t] = len(lst)
            continue
        for c in lst:
            cid = c.get("cosmeticId")
            if cid is None:
                continue
            items.append({
                "cosmeticId": cid, "cosmeticType": t, "cosmeticData": {},
                "active": False, "globalData": {}, "sourceData": {"source": "BLD3"},
            })
            # store shape: what getStoreItems returns, so the client registers it
            # and will apply this cosmetic's saved settings.
            store.append({
                "cosmeticId": cid, "cosmeticType": t,
                "cosmeticData": {"hot_cosmetic": False},
                "product_id": pid, "name": c.get("name") or ("%s %d" % (t, cid)),
                "price": 0, "category": t.lower(),
            })
            pid += 1
    open(out, "w", encoding="utf-8").write(
        json.dumps({"cosmetics": items}, separators=(",", ":")))
    store_path = os.path.join(os.path.dirname(out), "fullstore.json")
    open(store_path, "w", encoding="utf-8").write(
        json.dumps({"cosmetics": store, "latestProductIds": []}, separators=(",", ":")))
    print("wrote %d items -> %s" % (len(items), out))
    print("wrote %d items -> %s" % (len(store), store_path))
    print("types:", ", ".join(sorted({i["cosmeticType"] for i in items})))
    if skipped:
        print("skipped unverified types:", skipped)


if __name__ == "__main__":
    main()
