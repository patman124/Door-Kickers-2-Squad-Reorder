// Door Kickers 2: Squad Reorder - Modloader (dk2ml) plugin version.
// Ctrl + drag a trooper card onto another trooper card of the same class to swap the two.
// Classes the game's data treats as interchangeable (same class settings and equipment, e.g. Blue Vector's chalks) can be
// swapped across too.
// Works on the squad screen; everywhere else (e.g. mission planning) the game's own drag behaviour is left alone.
//
// Every game function and layout is looked up by name in the PDB the game ships. All game hooks are dk2ml safe
// hooks; the game's code is never patched.
#include <windows.h>
#include <stdint.h>
#include <string.h>

#include "dk2ml/dk2ml.h"

DK2ML_PLUGIN_MANIFEST(1, "Squad Reorder", "1.0.1", "patman124", "https://github.com/patman124/Door-Kickers-2-Squad-Reorder",
                      115);

static const DK2ML_API *g_api;

// ---------------------------------------------------------------- game functions
typedef struct { float x, y; } Vector2;
typedef BYTE *(*fn_get_trooper)(BYTE *slot);
typedef BYTE *(*fn_slot_below)(BYTE *gui);
typedef void  (*fn_delete_item)(BYTE *mgr, BYTE *item);
typedef void  (*fn_save)(void);
typedef BYTE *(*fn_squad_for)(BYTE *trooper);
typedef void  (*fn_cust_select)(BYTE *gui, BYTE *trooper);
typedef char  (*fn_is_customizing)(BYTE *gui);
typedef BYTE *(*fn_item_clone)(BYTE *item);
typedef void  (*fn_add_child)(BYTE *parent, BYTE *child);
typedef void  (*fn_set_origin)(BYTE *item, Vector2 v);
typedef void  (*fn_deploy_init)(BYTE *gui, unsigned squad, void *saved, char a, char b);
typedef BYTE *(*fn_get_class)(BYTE *lib, BYTE *className);     // ObjectLibrary::GetTrooperClass
typedef BYTE *(*fn_get_bindings)(BYTE *lib, BYTE *hashedName);  // ObjectLibrary::GetEquipmentBindings

static void *pDeployInit, *pDropSelection, *pTouch1Down, *pGuiUpdate;
static fn_deploy_init    DeployInit;
static fn_get_trooper    GetTrooper;
static fn_slot_below     GetSlotBelowSelection;
static fn_delete_item    DeleteItem;
static fn_save           RosterSave;
static fn_squad_for      EditSquadForTrooper;
static fn_cust_select    CustomizeSelectTrooper;
static fn_is_customizing IsCustomizing;
static fn_item_clone     ItemClone;
static fn_add_child      AddChild;
static fn_set_origin     SetLocalOrigin;
static BYTE            **g_pGUIManager;
static float            *m_cursor;        // PointerState::m_cursor (x, y)
static fn_get_class      GetTrooperClass;
static fn_get_bindings   GetEquipmentBindings;
static BYTE            **g_pObjectLibrary;

// ---------------------------------------------------------------- game layout, all resolved by name
static int32_t SQUAD_ID, SQUAD_NUM, SQUAD_TROOPERS, SQUAD_NEW_TROOPS, SQUAD_NEW_PROMOS;
static uint32_t TROOPER_SIZE;
static int32_t TROOPER_CLASS, TROOPER_ABILITIES, TROOPER_UPGRADES, ABILITIES_LIST, UPGRADES_LIST;
static int32_t GUI_DRAG_LAYER, GUI_SLOTS, GUI_DRAG, GUI_CUSTOMIZE;
static int32_t SLOTLIST_DATA, SLOTLIST_COUNT;
static int32_t SLOT_UI, SLOT_LINK, SLOT_IS_MAP, SLOT_ROSTER;
static int32_t MGR_WIDTH, MGR_HEIGHT, MGR_VIEWPORT;
static int32_t ITEM_PARENT, ITEM_GLOBAL_ORIGIN;
// for cross-class swaps (optional: without them only same-class swaps are allowed)
static int cross_class_ok;
static int32_t CLASS_NUM_SLOTS, CLASS_SUPPLY, CLASS_UPGRADES, CLASS_MAX_UPGRADEABLE, SSTR_HASH, UINTLIST_DATA,
               UINTLIST_COUNT, HSTR_HASH;
static uint32_t SSTR_SIZE, HSTR_SIZE;
static int class_upgrade_count;

#define MAX_TROOPERS 32   // newTroopsBitset/newPromotionsBitset are 32-bit: one bit per trooper index
static int32_t heap_ptrs[2];   // trooper fields that may point back into the trooper itself

// ---------------------------------------------------------------- state
static char last_init_a, last_init_b;
static int have_init, our_drag, pending_rebuild, pending_reselect;
static unsigned pending_squad;
static BYTE *pending_gui;
static BYTE empty_saved_list[32];   // empty List<sSavedDeployedHuman> for Deploy_Init (outlives the call: R15)

#define AT(p, off, type) (*(type *)((BYTE *)(p) + (off)))

static BYTE *drag_item(BYTE *gui) { return AT(gui, GUI_DRAG + SLOT_UI, BYTE *); }

static int in_mission_planning(BYTE *gui) {
    BYTE **slots = AT(gui, GUI_SLOTS + SLOTLIST_DATA, BYTE **);
    int n = AT(gui, GUI_SLOTS + SLOTLIST_COUNT, int);
    for (int i = 0; i < n; i++)
        if (slots[i] && AT(slots[i], SLOT_IS_MAP, BYTE)) return 1;
    return 0;
}

static BYTE *trooper_at(BYTE *squad, int i) { return squad + SQUAD_TROOPERS + (size_t)i * TROOPER_SIZE; }

static int trooper_index(BYTE *squad, BYTE *t) {
    int n = AT(squad, SQUAD_NUM, int);
    for (int i = 0; i < n && i < MAX_TROOPERS; i++)
        if (trooper_at(squad, i) == t) return i;
    return -1;
}

static void swap_bits(BYTE *squad, int32_t off, int a, int b) {
    unsigned bits = AT(squad, off, unsigned);
    unsigned ba = (bits >> a) & 1u, bb = (bits >> b) & 1u;
    bits &= ~((1u << a) | (1u << b));
    AT(squad, off, unsigned) = bits | (ba << b) | (bb << a);
}

// Swap two troopers in the squad: their data blocks, plus their "new trooper" and "new promotion" markers.
static void swap_troopers(BYTE *squad, int a, int b) {
    BYTE *ta = trooper_at(squad, a), *tb = trooper_at(squad, b);
    ptrdiff_t self_a[2], self_b[2];
    for (int f = 0; f < 2; f++) {
        BYTE *pa = AT(ta, heap_ptrs[f], BYTE *), *pb = AT(tb, heap_ptrs[f], BYTE *);
        self_a[f] = (pa >= ta && pa < ta + TROOPER_SIZE) ? pa - ta : -1;
        self_b[f] = (pb >= tb && pb < tb + TROOPER_SIZE) ? pb - tb : -1;
    }
    static BYTE tmp[0x4000];
    memcpy(tmp, ta, TROOPER_SIZE);
    memcpy(ta, tb, TROOPER_SIZE);
    memcpy(tb, tmp, TROOPER_SIZE);
    for (int f = 0; f < 2; f++) {
        if (self_a[f] >= 0) AT(tb, heap_ptrs[f], BYTE *) = tb + self_a[f];   // A now lives at b
        if (self_b[f] >= 0) AT(ta, heap_ptrs[f], BYTE *) = ta + self_b[f];
    }
    swap_bits(squad, SQUAD_NEW_TROOPS, a, b);
    swap_bits(squad, SQUAD_NEW_PROMOS, a, b);
}

static void end_drag(BYTE *gui) {
    BYTE *item = drag_item(gui);
    if (item && *g_pGUIManager) DeleteItem(*g_pGUIManager, item);
    AT(gui, GUI_DRAG + SLOT_UI, BYTE *) = NULL;
    AT(gui, GUI_DRAG + SLOT_LINK, BYTE *) = NULL;
    AT(gui, GUI_DRAG + SLOT_IS_MAP, BYTE) = 0;
    AT(gui, GUI_DRAG + SLOT_ROSTER, BYTE *) = NULL;
}

// Put the floating card under the mouse, with the same math the game's Deploy_Update uses in deploy mode.
static void ghost_to_cursor(BYTE *gui) {
    BYTE *ghost = drag_item(gui), *mgr = *g_pGUIManager;
    if (!ghost || !mgr) return;
    BYTE *parent = AT(ghost, ITEM_PARENT, BYTE *);
    int *vp = (int *)(mgr + MGR_VIEWPORT);   // x, y, width, height
    if (!vp[2] || !vp[3]) return;
    float w = (float)AT(mgr, MGR_WIDTH, int), h = (float)AT(mgr, MGR_HEIGHT, int);
    Vector2 v;
    v.x = (m_cursor[0] - (float)vp[0]) / (float)vp[2] * w - w * 0.5f;
    v.y = (m_cursor[1] - (float)vp[1]) / (float)vp[3] * h - h * 0.5f;
    if (parent) {
        Vector2 *po = (Vector2 *)(parent + ITEM_GLOBAL_ORIGIN);
        v.x -= po->x; v.y -= po->y;
    }
    SetLocalOrigin(ghost, v);
}

// ---------------------------------------------------------------- class interchangeability
static uint32_t fnv1a(const char *s) {   // the game's HashedString::CreateHash
    uint32_t h = 0x811c9dc5u;
    if (!s || !*s) return 0;
    while (*s) { h ^= (BYTE)*s++; h *= 0x1000193u; }
    return h;
}

// the equipment bound directly to a class name (unit-wide bindings apply to every class of the unit alike)
static void class_bindings(const char *name, const uint32_t **items, int *count) {
    static BYTE hs[64];   // HashedString with only the hash set (that's all the lookup reads)
    memset(hs, 0, sizeof hs);
    AT(hs, HSTR_HASH, uint32_t) = fnv1a(name);
    BYTE *list = GetEquipmentBindings(*g_pObjectLibrary, hs);
    *items = list ? AT(list, UINTLIST_DATA, const uint32_t *) : NULL;
    *count = list ? AT(list, UINTLIST_COUNT, int) : 0;
}

static int same_set(const uint32_t *a, int na, const uint32_t *b, int nb) {
    if (na != nb) return 0;
    for (int i = 0; i < na; i++) {
        int found = 0;
        for (int j = 0; j < nb && !found; j++) found = a[i] == b[j];
        if (!found) return 0;
    }
    return 1;
}

// Two classes are interchangeable when the game's data treats them alike: same class settings (squad slots, supply,
// upgrades) and the same equipment bound to each. Stock units never qualify; e.g. Blue Vector's chalks do.
static int classes_interchangeable(BYTE *srcTrooper, BYTE *dstTrooper) {
    if (!cross_class_ok || !*g_pObjectLibrary) return 0;
    BYTE *a = GetTrooperClass(*g_pObjectLibrary, srcTrooper + TROOPER_CLASS);
    BYTE *b = GetTrooperClass(*g_pObjectLibrary, dstTrooper + TROOPER_CLASS);
    if (!a || !b || a == b) return 0;
    if (AT(a, CLASS_NUM_SLOTS, int) != AT(b, CLASS_NUM_SLOTS, int) || AT(a, CLASS_SUPPLY, int) != AT(b, CLASS_SUPPLY, int) ||
        AT(a, CLASS_MAX_UPGRADEABLE, int) != AT(b, CLASS_MAX_UPGRADEABLE, int)) return 0;
    for (int i = 0; i < class_upgrade_count; i++) {
        int32_t o = CLASS_UPGRADES + i * (int32_t)SSTR_SIZE + SSTR_HASH;
        if (AT(a, o, uint32_t) != AT(b, o, uint32_t)) return 0;
    }
    const uint32_t *ia, *ib; int na, nb;
    class_bindings((char *)srcTrooper + TROOPER_CLASS, &ia, &na);
    class_bindings((char *)dstTrooper + TROOPER_CLASS, &ib, &nb);
    return same_set(ia, na, ib, nb);
}

// Card pressed. In customize mode (main-menu squad screen etc.) the game only selects the trooper and never starts a
// drag, so with Ctrl held we start the drag ourselves, like Deploy_Touch1Down does in deploy mode: clone the card and
// attach it to the deploy screen.
static void start_drag(BYTE *gui, BYTE *slot, BYTE *trooper) {
    if (drag_item(gui)) end_drag(gui);
    BYTE *layer = AT(gui, GUI_DRAG_LAYER, BYTE *);
    if (!layer) return;
    BYTE *ghost = ItemClone(AT(slot, SLOT_UI, BYTE *));
    if (!ghost) return;
    AddChild(layer, ghost);
    AT(gui, GUI_DRAG + SLOT_UI, BYTE *) = ghost;
    AT(gui, GUI_DRAG + SLOT_LINK, BYTE *) = slot;
    AT(gui, GUI_DRAG + SLOT_IS_MAP, BYTE) = 0;
    AT(gui, GUI_DRAG + SLOT_ROSTER, BYTE *) = trooper;
}

// Drop of a drag that we started. The caller removes the floating card afterwards.
static void finish_drop(BYTE *gui) {
    if (!have_init || in_mission_planning(gui)) return;   // Ctrl only matters when the drag starts
    ghost_to_cursor(gui);
    BYTE *src = GetTrooper(gui + GUI_DRAG);
    BYTE *slot = GetSlotBelowSelection(gui);
    BYTE *dst = (slot && !AT(slot, SLOT_IS_MAP, BYTE)) ? GetTrooper(slot) : NULL;
    if (!src || !dst || src == dst) return;

    BYTE *squad = EditSquadForTrooper(src);
    if (!squad || squad != EditSquadForTrooper(dst)) return;
    int cross = strncmp((char *)src + TROOPER_CLASS, (char *)dst + TROOPER_CLASS, 48) != 0;
    if (cross && !classes_interchangeable(src, dst)) return;
    int from = trooper_index(squad, src), to = trooper_index(squad, dst);
    if (from < 0 || to < 0) return;

    // the customize panel's trooper, as an index, so the panel keeps showing the same person
    BYTE *cust = AT(gui, GUI_CUSTOMIZE, BYTE *);
    int cust_idx = cust ? trooper_index(squad, cust) : -1;

    end_drag(gui);
    swap_troopers(squad, from, to);
    if (cross) {   // each slot keeps its class: the two people trade classes along with their places
        BYTE *ca = trooper_at(squad, from) + TROOPER_CLASS, *cb = trooper_at(squad, to) + TROOPER_CLASS, t[0x100];
        memcpy(t, ca, SSTR_SIZE); memcpy(ca, cb, SSTR_SIZE); memcpy(cb, t, SSTR_SIZE);
    }
    g_api->Log("swapped troopers %d <-> %d in squad %u%s", from, to, AT(squad, SQUAD_ID, unsigned),
               cross ? " (across interchangeable classes)" : "");
    if (cust_idx >= 0) {
        int ni = cust_idx == from ? to : cust_idx == to ? from : cust_idx;
        AT(gui, GUI_CUSTOMIZE, BYTE *) = trooper_at(squad, ni);
    }
    RosterSave();

    // The panel is rebuilt at the start of the next GameGUI::Update, not here: we are inside the card button's
    // OnCursorUp, and rebuilding now would delete that button while its code is still running.
    pending_gui = gui;
    pending_squad = AT(squad, SQUAD_ID, unsigned);
    pending_reselect = cust_idx >= 0;
    pending_rebuild = 1;
}

// ---------------------------------------------------------------- hooks
static int DeployInitPre(DK2ML_Regs *r, void *u) {
    (void)u;
    last_init_a = (char)DK2ML_Arg(r, 3);
    last_init_b = (char)DK2ML_Arg(r, 4);
    have_init = 1;
    return DK2ML_CALL_ORIGINAL;
}

static int Touch1DownPre(DK2ML_Regs *r, void *u) {
    (void)u;
    BYTE *gui = (BYTE *)DK2ML_Arg(r, 0), *button = (BYTE *)DK2ML_Arg(r, 1);
    if (!button || !have_init) return DK2ML_CALL_ORIGINAL;
    // Ctrl alone or with Shift; not with Alt (R27: leave other combinations to other mods)
    if (!(GetAsyncKeyState(VK_CONTROL) & 0x8000) || (GetAsyncKeyState(VK_MENU) & 0x8000)) return DK2ML_CALL_ORIGINAL;
    if (in_mission_planning(gui)) return DK2ML_CALL_ORIGINAL;

    BYTE *card = AT(button, ITEM_PARENT, BYTE *), *slot = NULL;
    BYTE **slots = AT(gui, GUI_SLOTS + SLOTLIST_DATA, BYTE **);
    int n = AT(gui, GUI_SLOTS + SLOTLIST_COUNT, int);
    for (int i = 0; i < n; i++)
        if (slots[i] && AT(slots[i], SLOT_UI, BYTE *) == card) { slot = slots[i]; break; }
    BYTE *trooper = (slot && !AT(slot, SLOT_IS_MAP, BYTE)) ? GetTrooper(slot) : NULL;
    if (!trooper) return DK2ML_CALL_ORIGINAL;

    start_drag(gui, slot, trooper);
    our_drag = drag_item(gui) != NULL;
    ghost_to_cursor(gui);
    return DK2ML_SKIP_ORIGINAL;
}

static int DropSelectionPre(DK2ML_Regs *r, void *u) {
    (void)u;
    if (!our_drag) return DK2ML_CALL_ORIGINAL;
    BYTE *gui = (BYTE *)DK2ML_Arg(r, 0);
    our_drag = 0;
    finish_drop(gui);
    end_drag(gui);
    return DK2ML_SKIP_ORIGINAL;
}

static int GuiUpdatePre(DK2ML_Regs *r, void *u) {
    (void)u;
    r->scratch[0] = DK2ML_Arg(r, 0);   // `this` for the post callback (rcx doesn't survive the call)
    if (pending_rebuild) {
        pending_rebuild = 0;
        BYTE *gui = pending_gui;
        DeployInit(gui, pending_squad, empty_saved_list, last_init_a, last_init_b);
        if (pending_reselect && CustomizeSelectTrooper && IsCustomizing(gui) && AT(gui, GUI_CUSTOMIZE, BYTE *))
            CustomizeSelectTrooper(gui, AT(gui, GUI_CUSTOMIZE, BYTE *));
    }
    return DK2ML_CALL_ORIGINAL;
}

// keep our floating card under the mouse (the game only does this in deploy mode)
static void GuiUpdatePost(DK2ML_Regs *r, void *u) {
    (void)u;
    BYTE *gui = (BYTE *)r->scratch[0];
    if (our_drag && drag_item(gui)) ghost_to_cursor(gui);
}

// ---------------------------------------------------------------- init
static int missing;
static void *sym(const char *name) {
    void *p = g_api->ResolveSymbol(name);
    if (!p) { g_api->Log("not found: %s", name); missing++; }
    return p;
}
static int32_t field(const char *type, const char *name) {
    int32_t o = g_api->GetFieldOffset(type, name);
    if (o < 0) { g_api->Log("not found: %s::%s", type, name); missing++; }
    return o;
}

static int hook(void *target, DK2ML_PreFn pre, DK2ML_PostFn post) {
    return g_api->CreateSafeHook(target, pre, post, NULL) == DK2ML_OK && g_api->EnableHook(target) == DK2ML_OK;
}

DK2ML_EXPORT int DK2ML_PluginInit(const DK2ML_API *api, const DK2ML_PluginInfo *info) {
    (void)info;
    g_api = api;

    pDeployInit    = sym("GameGUI::Deploy_Init");
    pDropSelection = sym("GameGUI::Deploy_DropSelection");
    pTouch1Down    = sym("GameGUI::Deploy_Touch1Down");
    pGuiUpdate     = sym("GameGUI::Update");
    DeployInit             = (fn_deploy_init)pDeployInit;
    GetTrooper             = (fn_get_trooper)sym("GameGUI::sDeploySlot::GetTrooper");
    GetSlotBelowSelection  = (fn_slot_below)sym("GameGUI::Deploy_GetDeploySlotBelowSelection");
    IsCustomizing          = (fn_is_customizing)sym("GameGUI::Deploy_IsCustomizing");
    // optional: game 1.15 inlined it away; without it the open loadout panel just isn't re-selected after a swap
    CustomizeSelectTrooper = (fn_cust_select)g_api->ResolveSymbol("GameGUI::Customize_OnTrooperSelected");
    EditSquadForTrooper    = (fn_squad_for)sym("Roster::EditSquadForTrooper");
    RosterSave             = (fn_save)sym("Roster::Save");
    DeleteItem             = (fn_delete_item)sym("GUIManager::DeleteItem");
    ItemClone              = (fn_item_clone)sym("GUI::Item::Clone");
    AddChild               = (fn_add_child)sym("GUI::Item::AddChild");
    SetLocalOrigin         = (fn_set_origin)sym("GUI::Item::SetLocalOrigin");
    g_pGUIManager          = (BYTE **)sym("g_pGUIManager");
    m_cursor               = (float *)sym("PointerState::m_cursor");

    SQUAD_ID          = field("Roster::Squad", "id");
    SQUAD_NUM         = field("Roster::Squad", "numInRoster");
    SQUAD_TROOPERS    = field("Roster::Squad", "roster");
    SQUAD_NEW_TROOPS  = field("Roster::Squad", "newTroopsBitset");
    SQUAD_NEW_PROMOS  = field("Roster::Squad", "newPromotionsBitset");
    TROOPER_CLASS     = field("Roster::Trooper", "className");
    TROOPER_ABILITIES = field("Roster::Trooper", "innateAbilities");
    TROOPER_UPGRADES  = field("Roster::Trooper", "upgrades");
    ABILITIES_LIST    = field("List<sHumanInnateAbility>", "m_list");
    UPGRADES_LIST     = field("List<StaticString<48> >", "m_list");
    GUI_DRAG_LAYER    = field("GameGUI", "m_pDeployScreen");
    GUI_SLOTS         = field("GameGUI", "m_deploySlots");
    GUI_DRAG          = field("GameGUI", "m_deploySelection");
    GUI_CUSTOMIZE     = field("GameGUI", "m_pCustomizeSelection");
    SLOTLIST_DATA     = field("List<GameGUI::sDeploySlot *>", "m_list");
    SLOTLIST_COUNT    = field("List<GameGUI::sDeploySlot *>", "m_elements");
    SLOT_UI           = field("GameGUI::sDeploySlot", "pUI");
    SLOT_LINK         = field("GameGUI::sDeploySlot", "pDeployedLink");
    SLOT_IS_MAP       = field("GameGUI::sDeploySlot", "isMapSlot");
    SLOT_ROSTER       = field("GameGUI::sDeploySlot", "roster");   // union; roster.pTrooper is its first member
    MGR_WIDTH         = field("GUIManager", "m_width");
    MGR_HEIGHT        = field("GUIManager", "m_height");
    MGR_VIEWPORT      = field("GUIManager", "m_viewport");
    ITEM_PARENT       = field("GUI::Item", "m_parent");
    ITEM_GLOBAL_ORIGIN = field("GUI::Item", "m_globalOrigin");
    TROOPER_SIZE      = api->GetTypeSize("Roster::Trooper");
    if (!TROOPER_SIZE || TROOPER_SIZE > 0x4000) { api->Log("unexpected size of Roster::Trooper: %u", TROOPER_SIZE); missing++; }
    if (missing) { api->Log("Disabled: %d game name(s) not found (game update?)", missing); return 1; }

    // cross-class swaps: optional, so a missing name only switches that part off
    int before = missing;
    GetTrooperClass       = (fn_get_class)sym("ObjectLibrary::GetTrooperClass");
    GetEquipmentBindings  = (fn_get_bindings)sym("ObjectLibrary::GetEquipmentBindings");
    g_pObjectLibrary      = (BYTE **)sym("g_pObjectLibrary");
    CLASS_NUM_SLOTS       = field("ArmyOrg::TrooperClass", "numSlots");
    CLASS_SUPPLY          = field("ArmyOrg::TrooperClass", "supply");
    CLASS_UPGRADES        = field("ArmyOrg::TrooperClass", "upgrades");
    CLASS_MAX_UPGRADEABLE = field("ArmyOrg::TrooperClass", "maxUpgradeable");
    SSTR_HASH             = field("StaticString<48>", "m_hash");
    UINTLIST_DATA         = field("List<unsigned int>", "m_list");
    UINTLIST_COUNT        = field("List<unsigned int>", "m_elements");
    HSTR_HASH             = field("HashedString", "m_hash");
    SSTR_SIZE             = api->GetTypeSize("StaticString<48>");
    HSTR_SIZE             = api->GetTypeSize("HashedString");
    if (missing == before && SSTR_SIZE && SSTR_SIZE <= 0x100 && HSTR_SIZE && HSTR_SIZE <= 64 &&
        CLASS_MAX_UPGRADEABLE > CLASS_UPGRADES) {
        class_upgrade_count = (CLASS_MAX_UPGRADEABLE - CLASS_UPGRADES) / (int32_t)SSTR_SIZE;   // the upgrades array
        cross_class_ok = class_upgrade_count > 0 && class_upgrade_count <= 16;
    }
    if (!cross_class_ok) api->Log("cross-class swaps off (class data not found); same-class swaps still work");
    missing = before;

    heap_ptrs[0] = TROOPER_ABILITIES + ABILITIES_LIST;
    heap_ptrs[1] = TROOPER_UPGRADES + UPGRADES_LIST;

    if (!hook(pDeployInit, DeployInitPre, NULL) || !hook(pTouch1Down, Touch1DownPre, NULL) ||
        !hook(pDropSelection, DropSelectionPre, NULL) || !hook(pGuiUpdate, GuiUpdatePre, GuiUpdatePost)) {
        api->Log("Disabled: a hook could not be created");
        return 2;
    }
    api->Log("OK: Ctrl + drag a trooper onto another of the same (or an interchangeable) class to swap them");
    return 0;
}
