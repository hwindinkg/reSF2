#pragma once

// Item catalog — the res/list.xml <Items> (JS `p.items`, class `it` g="5A").
//
// JS study (sf2.502f0946.js):
//   - `it.parse` (L86475) reads every <Item> into `Xm` and buckets them by
//     `type` (I enum L1271963: `I.vg="Weapon"`, `I.Ai="Armor"`,
//     `I.Bi="Helm"`, `I.Vh="Ranged"`, `I.Cf="Magic"`):
//       Weapon -> `Au`, Armor -> `Cva`, Helm -> `sDa`, Ranged -> `WFa`,
//       Magic -> `SJa` (the shop-tab lists).
//   - Each Item carries the list.xml attributes: Name, Type, SubType,
//     Price (gold), BonusPrice (premium), Model, Image, Level, WeaponDamage,
//     BodyDefense/HeadDefense, UnarmedDamage, MagicDamage, ShopHide/Hidden,
//     PaidItem.
//   - The shop screen (Oa g="468") shows the priced items; the purchase
//     flow is `Pa.iwa` (L629626) — money check `p.o.Tb >= a.jp()`, deduct
//     `p.o.Fr(b)`, add `Pa.gI` (L628934) -> `p.o.xa.Oo` -> save.
//
// The native port keeps the same fields the shell needs: the shop item
// list (Weapon/Armor/Helm with a gold Price, not ShopHide/Hidden/Paid) and
// the Model names for the fighter rebuild. The ItemCatalog is pure data +
// parse — no platform code (portable C++17).

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace sf2::app {

// One list.xml `<Perks>`/`<Enchantments><Perk Name>` binding (JS `xe`
// be-entry, L1257): the perk name + its `<Set>` overrides. `enchant`
// marks `<Enchantments>` rows (budget path `sOa`, PERKS §4).
struct ItemPerkRef {
    std::string name;
    std::map<std::string, double> set_num;
    std::map<std::string, std::string> set_str;
    bool enchant = false;
};

// One `<OfferConditions>` leaf (JS `yb` node kept in the offer's `CE`,
// item ctor L166270 `d(a.A("OfferConditions"),this.CE)`). `Ti(a)`
// (L180xxx) requires EVERY leaf to hold before the offer may start.
struct OfferCondition {
    std::string kind;    // Equal|Greater|GreaterEqual|Less|LessEqual|Contains|Starts|Ends
    std::string value1;  // Value1
    std::string value2;  // Value2
    bool invert = false; // Not="1"
};

// One `<Upgrade>` row of an `<Upgrades>` block (JS `wf` g="99", L351-354;
// `wf.gfb` L351-353 reads the attrs). The row carries a tier id (`Tc` =
// `UpgradeLevel`) plus the per-tier stat/price overrides the upgrade grants.
struct UpgradeRow {
    int tc = 0;            // `Tc`  <- UpgradeLevel (tier id; 100/300/600/...)
    int level = 0;         // `level` <- Level (required player level)
    // `Sg` <- Price. The shipped `<Upgrade>` prices reach 1.5e13 (the JS `xb`
    // is a float64), so this MUST be 64-bit — an `int` clamps to INT_MAX.
    std::int64_t price = 0;
    int bonus_price = 0;   // `od`  <- BonusPrice (Ruby/crystal cost)
    int milestone = 0;     // `Og`  <- Milestone
    int delivery_sec = 0;  // `Ec`  <- DeliveryTime
    int delivery_gems = 0; // `Od`  <- BonusDeliveryPrice
    // The row's combat-stat overrides (`wf.gfb` L352: `for(e of v.eo.attributes)
    // a.attributes.get(e.name)!=null && this.values.attributes.set(e.name,...)`).
    std::map<std::string, int> attributes;
};

// One global `<UpgradeList><Upgrades Name=.. ItemType=..>` block (JS `lt`
// g="9C", L355; `it.qkb` L164). `S7a(item)` L165 returns the block whose
// `Name` equals the item's `<Upgrades Template>` (`CatalogItem::upgrade_template`).
struct UpgradeTemplate {
    std::string name;              // `type` <- Name ("Weapon_Bonus")
    std::string item_type;         // `CR`   <- ItemType ("Weapon")
    std::vector<UpgradeRow> rows;  // `ena`
};

// `item.vu(level, tier, cur, next)` L340 result (JS `zf.uu` L1260 reads the
// two `ja` out-params into `OH`/`Qi`). `current` = the row with `Tc == tier`
// (the owned tier's clone, `OH`); `next` = the next eligible upgrade row
// (`Qi`, the one the two upgrade buttons price).
struct ItemUpgradeState {
    UpgradeRow current;
    bool has_current = false;  // `OH != null`
    UpgradeRow next;
    bool has_next = false;  // `Qi != null`
    bool has_rows = false;  // `RB` = `ib.zz().length > 0`
    bool maxed = false;     // `zN` = `RB && Qi == null` (no next tier)
};

// One list.xml <Item> (JS `p.items.Xm` element).
struct CatalogItem {
    std::string name;       // Name ("WEAPON_KNIVES")
    std::string type;       // Type ("Weapon"/"Armor"/"Helm"/"Ranged"/"Magic")
    std::string subtype;    // SubType ("Knives", "" for armor/helm)
    // PackLabel — the JS item `lock` (`pL` L322: `this.lock = PackLabel ??
    // GroupID`). Groups a shop pack / equipment set; the `ToggleItems` action
    // (`Io` L1107 -> `p.items.Jrb`/`hnb` L167) equips/unequips every item whose
    // `lock` matches the resolved Label.
    std::string pack_label;
    // JS `kt.rcb` L176873 (the `PUa.create` gate): the raw `Labels` attr. A
    // NON-empty `|`-split list must contain "PAID" (`kt.mUa`) or the row is
    // dropped BEFORE it ever enters `p.items.Xm` (no bucket, no `$b` match).
    // Shipped: 1 row (`Unlimited_Energy`, Type="Consumable",
    // Labels="CHINAF2P") is filtered out by this gate.
    std::string labels;
    std::string model;      // Model ("mdl_weapon_knives", "" when none)
    std::string image;      // Image (the shop card art ref)
    // Price (gold; the JS `jp()` uses `mi` when no price attr — the shipped
    // priced items carry Price). JS numbers are float64 and the shipped rows
    // reach 1.9e13, so int64 (exact to 2^53) — not 32-bit int.
    std::int64_t price = 0;
    // BonusPrice (the JS item `od`; `nn()` = `od` with any discount). The
    // Ruby/crystal cost shown at the `pVa` RubyButton (`Ne.Wub` L2254) and
    // charged by `Pa.EYa` L1228 (`p.o.fd >= a.nn()`). Items with no `Price`
    // but a `BonusPrice` are crystal-only shop rows (120 shipped).
    int bonus_price = 0;
    int level = 1;          // Level
    // `Level` attr PRESENT (JS `xf` = `u.I(Level)`; null when absent).
    // `?Item[x].Level` answers "null" for a Level-less row (`cdb` L977).
    bool has_level = false;
    // JS item ctor L326: `this.Tg = u.I(a.attributes.get("UpgradeLevel"))` —
    // the item's base upgrade tier (0 when absent; 342 shipped `<Item>` rows
    // carry it). `zf.Np(Ce)` mirrors it into the save's owned-item node.
    int upgrade_level = 0;  // `Tg`
    // JS item ctor L327: `this.D6 = <Upgrades Template>` (`dkb` L342 keys the
    // global `<UpgradeList>` block via `S7a` L165). Empty when no `<Upgrades>`.
    std::string upgrade_template;  // `D6`
    // JS `this.eB` (`dkb` L342): the inline `<Upgrades><Upgrade>` rows.
    std::vector<UpgradeRow> upgrades;
    int weapon_damage = 0;  // WeaponDamage
    int body_defense = 0;   // BodyDefense
    int head_defense = 0;   // HeadDefense
    int unarmed_damage = 0; // UnarmedDamage
    int magic_damage = 0;   // MagicDamage (Magic items; Ranged carries none)
    int delivery_sec = 0;   // DeliveryTime/Ec (timed delivery; 0 = instant)
    int delivery_coin = 0;  // MoneyDeliveryPrice (O2 instant-delivery fee)
    int delivery_gems = 0;  // BonusDeliveryPrice (Od instant-delivery fee)
    // JS `Mn`/`Ip` (item ctor L164808/164852:
    // `this.Mn=xb(a.attributes.get("RecieveGold"))`,
    // `this.Ip=xb(a.attributes.get("RecieveBonus"))`). `?Item[x].RecieveGold`
    // -> `K.T(c.Mn)`, `.RecieveBonus` -> `K.T(c.Ip)` (`cdb` L978).
    int recieve_gold = 0;   // RecieveGold
    int recieve_bonus = 0;  // RecieveBonus
    int silent_recieve = 0; // SilentRecieve (JS gU; 0 = can be marked new)
    bool shop_hide = false; // ShopHide="1" (not offered in the shop)
    bool hidden = false;    // Hidden="1"
    bool paid = false;      // PaidItem="Paid"/"SuperPaid" (premium-only)
    // JS `this.S5 = u.ka(SingleTimeBuy)` (L164197). `Scb()` L167xxx =
    // `S5 ? p.o.xa.Qj(name)!=null : false` — a SingleTimeBuy row the player
    // already owns is dropped from the shop list (`v.Uv` L626906). Shipped: 2
    // rows (`Unlimited_Energy`), both unreachable in the tabs.
    bool single_time_buy = false;
    // Raw `PaidItem` attr (`D3`, ctor default "None") — `?Purchase[x].PaidItem`
    // returns this string (`IJa` L980).
    std::string paid_item = "None";
    // JS item ctor L321-327: `this.badge = Badge ?? ""` (the `I.QPa`
    // "MostPopular" / `I.PPa` "BestValue" sale-flag switch, `ns.j5` L2309) and
    // `this.bU = ShopLabel ?? ""` (the `pieces/Stripe` badge text). Both are
    // ABSENT from the shipped list.xml (0 rows), so the `bU` branch never fires.
    std::string badge;       // Badge
    std::string shop_label;  // ShopLabel (`bU`)
    // JS `this.Ms = u.I(a.attributes.get("AddPercent"))` (L326) and
    // `this.Zz = u.ka(a.attributes.get("ConsumableProduct"))` (L324). The sale
    // gate `a = bc.Zz && bc.Ms > 0` (L2308) drives the `Di` badge on the
    // RealMoneyItem rows (35 `AddPercent` / 46 `ConsumableProduct` shipped).
    int add_percent = 0;             // AddPercent
    bool consumable_product = false; // ConsumableProduct="1"
    // JS item ctor L164: `this.Hp` is `RealPrice` (leading currency char
    // stripped, first space token) or `RealPriceConst`. `ICa()` L169073 =
    // `kc(this.Hp) > 1E-10` gates the Ruby/IAP tab (`Oa.f5` case 5 filter,
    // L1177372) and the shop detail buy button (`Aa.xf<=bb() && (type!=wk ||
    // ICa())`, L1156807). True when the row carries a positive real price.
    bool has_real_price = false;
    std::vector<ItemPerkRef> perks;  // `<Perks>` + `<Enchantments>` rows
    // The item's combat stats (JS `this.attributes`, a `ud` map; item ctor
    // `for(e of v.eo.attributes) node.attributes.get(e.name)!=null &&
    // this.attributes.set(e.name, u.I(...))`). Raw list.xml XML-attribute
    // values keyed by attribute name — `ms.setParameters` (JS L2274) walks
    // `v.eo.attributes` and reads `a.attributes.get(h.name, out)` to build the
    // shop detail's attribute list. Only the names that appear as XML
    // attributes are present.
    std::map<std::string, int> attributes;
    // Owned-equip status comes from the save (users.xml <Items>), not here.

    // --- shop-offer definition (JS `hh`/`pl`, built for every list.xml item
    // whose `SubType` is "Offer"/"DailyOffer" — `mt.Mga` L175260, bucketed
    // into the catalog's `gHa` by `Lia` L86475). The controller (`nt` g="5B",
    // `p.Cw.It`) wraps each into an `hh` (lp 0) or `pl` (lp 1, DailyOffer).
    // These ARE NOT the EDiscount `yf` offer (`EngineItemOffer` in
    // quest_engine.hpp) — that is the `Pn`/`EDiscount` price override.
    bool is_offer = false;             // `mt.Mga`: SubType in {Offer, DailyOffer}
    std::string offer_kind;            // JS `Yb` (SubType): "Offer"|"DailyOffer"
    std::string offer_text;            // `text` <- Text (dialog Title)
    // Raw list.xml `Description` for EVERY item (JS item ctor keeps it as the
    // def's `text`); the Seal tab's info panel shows `Y.na(ib.text)`
    // (`bs.refresh` L92570-92573).
    std::string description;
    std::string offer_description;     // `description` <- Description
    std::string offer_profit_image;    // `Xt` <- ProfitImage
    std::string offer_button_image;    // `dZ` <- ButtonImage (map-button art)
    std::string offer_real_price;      // `xr` <- RealPrice ("$2.99")
    std::string offer_focus_on_buy;    // `O_` <- FocusOnBuy
    bool offer_show_last_chance = false;  // `dU` <- ShowLastChance (`u.ka`)
    int offer_duration = 0;            // `duration` <- Duration (seconds)
    std::vector<std::string> offer_items;  // `Ht` <- <OfferItems><Item Name>
    std::vector<OfferCondition> offer_conditions;  // `CE` <- <OfferConditions>
};

// JS shop-detail availability gate (L1156807):
//   `this.Aa.xf <= p.o.bb() && (this.Aa.type != I.wk || this.Aa.ICa())`.
// `this.Aa` = the selected `CatalogItem`; `xf` = the item's `Level` attr
// (`u.I(a.attributes.get("Level"))`, absent -> 0, NOT the port's default 1);
// `p.o.bb()` = the player level (`ZB`); `I.wk` = "RealMoneyItem" (L1272053);
// `ICa()` L169073 = `kc(this.Hp) > 1E-10` = `has_real_price` (item_catalog.cpp
// L468-486). When false the JS runs `Zdb()` (dim `wa(.7)` + disable `Nf=!1`,
// L1159395) instead of `Sxb()` (enable, L1159486). This is the SAME predicate
// the price-plate purchase path and the click dispatch use.
inline bool shop_detail_buy_available(const CatalogItem& it, int player_level) {
    const int req = it.has_level ? it.level : 0;  // `xf` (null -> 0)
    return req <= player_level &&
           (it.type != "RealMoneyItem" || it.has_real_price);  // `I.wk` / `ICa()`
}

// Parses list.xml into the item list (JS `it.parse`). `xml_text` is the
// extracted list.xml document. Throws std::runtime_error on malformed XML.
std::vector<CatalogItem> parse_item_catalog(const std::string& xml_text);

// The shop-visible subset (JS `Oa.f5` tab lists): non-hidden, non-paid
// Weapon/Armor/Helm items with a gold Price.
std::vector<CatalogItem> shop_items(const std::vector<CatalogItem>& all);

// One `internal_settings.xml` `<Attributes><Attribute>` definition (JS `gp`,
// built by `ow.parse` L615263 into `v.eo.attributes`). `ms.setParameters`
// (JS L2274) iterates these in file order; `fi.init` (L2270-2271) resolves the
// row icon as `"attributes/" + Icon` in atlas 248 (fallback: `Icon` in 266).
struct ShopAttributeDef {
    std::string name;        // `Name`  ("WeaponDamage")
    std::string icon;        // `Icon`  ("weapon_attack"; "" when the XML has none)
    std::string bar_scale;   // `BarScale` (`gp.bP`, `ow.parse` L615845); "" if absent
    // `hidden` (`Hidden`), `shop_hidden` (`ShopHidden`, JS `Jla`),
    // `profile_hidden` (`ProfileHidden`, JS `DJa`) — `ow.parse` L615263 sets
    // all three via `u.ka` (L1262938: null -> false, "1"/"true" -> true).
    // The shop detail list (`ms.setParameters` L1170616) skips only `hidden`;
    // the profile parameter list (`ps.pca` L1171510) skips `hidden||Jla`.
    bool hidden = false;
    bool shop_hidden = false;
    bool profile_hidden = false;
};

// One `<Limit>` row of a `<BarScale>` (JS `Ew` L659xxx; filled by `Nv.kBa`
// L659xxx): `LevelMultiplier`/`Shift`/`LeftLimit`/`RightLimit` default to -1
// and `Level` (a `a|b|c` list) to empty (the no-Level default row).
struct ShopBarScaleLimit {
    float level_multiplier;   // `LevelMultiplier` (`yFa`)
    int shift;                // `Shift` (`shift`)
    int left_limit;           // `LeftLimit` (`rFa`)
    int right_limit;          // `RightLimit` (`MKa`)
    std::vector<int> levels;  // `Level` (`ir`; empty = the default row)
};

// One `internal_settings.xml` `<BarScale>` (JS `Nv`, L659xxx; `Mv.parse`
// L604556). `type` = `Type` (default "Linear"), `power` = `Power` (`dk`),
// `min` = `Min` (`min`). The shop path (`fi.tbb` L2272-2273, `b=true`) reads
// `item_limits` (`dha` via `f7a`/`g7a`); `attribute_limits` (`kba`) is the
// profile path (`ps` L2277) and is kept only for table fidelity.
struct ShopBarScale {
    std::string name;
    std::string type;
    float power = 0.0f;
    float min = 0.0f;
    std::vector<ShopBarScaleLimit> attribute_limits;  // `<AttributeLimits>` (`kba`)
    std::vector<ShopBarScaleLimit> item_limits;       // `<ItemLimits>` (`dha`)
};

// JS `fi.Z7a` (L2273-2274): the value -> bar-fill ratio for one shop attribute
// row (`fi.Gr` L2273 `this.vH.Gr(this.Z7a(a), b)`). Resolves `bar_scale` in the
// `v.Ova` (`Mv` L604556) table, selects its `<ItemLimits>` row for
// `player_level`, and applies the `Exp`/`Linear` formula clamped to
// `[max(0,Min), 1]` (`v.BP` = `<DamageDoublingRange>` = 10).
float shop_attribute_bar_fill(const std::string& bar_scale, int value, int player_level);

// Parses the shipped `internal_settings.xml` `<Attributes>` + `<BarScales>`
// into the runtime tables the JS builds in `v.eo` (`ow.parse` L615263) and
// `v.Ova` (`Mv.parse` L604556). Idempotent; `shop_attribute_defs` /
// `shop_attribute_bar_fill` lazily load the canonical extracted file when
// this was not called (the JS parses both once at config load).
void load_shop_tables_from_settings(const std::string& xml_text);

// [probe] Re-parses `internal_settings.xml` and asserts the runtime tables
// (`shop_attribute_defs` / the `v.Ova` bar scales) equal the shipped XML,
// logging counts + a value checksum. Returns the mismatch count (0 = PASS).
int run_shop_tables_probe();

// The shipped `<Attributes>` defs, parsed from `internal_settings.xml`
// `<Attributes>` in file order (JS `ow.parse` L615263 -> `v.eo.attributes`).
// The shop detail list (`ms.setParameters` L1170616) skips only `hidden`
// (`!h.hidden`), so `CriticalRating` (`ShopHidden="1"`, no `Hidden`) IS
// included there; the profile list (`ps.pca` L1171510) also skips
// `shop_hidden`.
const std::vector<ShopAttributeDef>& shop_attribute_defs();

// Parses the global `<UpgradeList>` of list.xml (JS `it.qkb` L164: each
// `<Upgrades Name= ItemType=>` block with its `<Upgrade>` rows). `xml_text`
// is the same list.xml document `parse_item_catalog` consumes.
std::vector<UpgradeTemplate> parse_upgrade_list(const std::string& xml_text);

// JS `On.S` / `it.hz` (`On` EDenomination L534501): when the denomination
// changes from `old_digits` to `new_digits`, `p.items.hz(old_digits)` scales
// every catalog item's `mi` (`Price`), the inline `<Upgrades><Upgrade>` and
// global `<UpgradeList>` row `values.Sg` (`Price`), and a RealMoneyItem's
// `Mn` (`RecieveGold`). `v.Vk(a,b)` is `ceil(a / 10^(new_digits - old_digits))`
// evaluated in JS float64. `it.parse`/`Edb` also call `hz()` with old=0 on
// boot, scaling the raw list.xml values to the saved `DenominationDigits`.
std::int64_t denomination_vk(std::int64_t value, int new_digits, int old_digits);
double denomination_vk_double(double value, int new_digits, int old_digits);
void apply_item_denomination_scale(CatalogItem& item, int old_digits,
                                   int new_digits);
void apply_catalog_denomination_scale(std::vector<CatalogItem>& items,
                                      int old_digits, int new_digits);
void apply_upgrade_list_denomination_scale(std::vector<UpgradeTemplate>& templates,
                                           int old_digits, int new_digits);

// `it.S7a(item)` L165: the `<Upgrades>` block named by the item's
// `<Upgrades Template>` (`CatalogItem::upgrade_template`); null when none.
const UpgradeTemplate* find_upgrade_template(const std::vector<UpgradeTemplate>& templates,
                                             const CatalogItem& item);

// `item.zz(a,b)` L337: the candidate upgrade rows = the inline `eB` rows plus
// the `D6` template rows whose `Tc` exceeds the max inline `Tc`, sorted by
// `Tc`. `only_above_tier` = the `zz(true)` filter (`Tc > item.upgrade_level`).
std::vector<UpgradeRow> item_upgrade_candidates(const CatalogItem& item,
                                                const std::vector<UpgradeTemplate>& templates,
                                                bool only_above_tier = false);

// `item.vu(level, tier, cur, next)` L340: resolve the CURRENT tier row (exact
// `Tc == tier`) and the NEXT upgrade row. The milestone rule (L340): among
// rows with `level <= player_level` and `Tc > tier`, a `Milestone>0` row is
// only eligible once `level >= tier/100 + cap` (`cap` = `v.xIa.Gb(type)`,
// L1188 — 1 for every shipped type); non-milestone rows are always eligible.
ItemUpgradeState resolve_item_upgrade(const CatalogItem& item,
                                      const std::vector<UpgradeTemplate>& templates,
                                      int tier, int player_level);

// `v.xIa.Gb(type)` L1188 (`bw` parsed from `internal_settings.xml`
// `<OutdateLevels>`): the per-type cap added to `tier/100` in the milestone
// gate. The shipped table is `[{Value=1,Type=null},{Value=1,Type="Ranged|Magic"}]`
// — 1 for Weapon/Armor/Helm (no `cw` matches -> first value) and 1 for
// Ranged/Magic (`Xcb` match) — so the cap is 1 for every type.
int shop_upgrade_level_cap(const std::string& type);

} // namespace sf2::app
