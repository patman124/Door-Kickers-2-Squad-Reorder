// Door Kickers 2: Squad Reorder
// Ctrl + drag a trooper card onto another trooper card of the same class to swap the two. Classes the game's data
// treats as interchangeable (same class settings and equipment, e.g. Blue Vector's chalks) can be swapped across too.
// Works on the squad screen; everywhere else (e.g. mission planning) the game's own drag behaviour is left alone.
// Loaded as a winmm.dll proxy (all winmm functions are forwarded to the system DLL).
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>

int winmm_load(void);   // winmm_proxy.c

// ---------------------------------------------------------------- logging
static FILE *logf;
static void logmsg(const char *fmt, ...) {
    if (!logf) return;
    va_list ap; va_start(ap, fmt); vfprintf(logf, fmt, ap); va_end(ap);
    fputc('\n', logf); fflush(logf);
}

// ---------------------------------------------------------------- game layout (v1.14)
#define SQUAD_ID           0x0       // uint
#define SQUAD_NUM_TROOPERS 0x5c      // int
#define SQUAD_TROOPERS     0x60      // Trooper[...] inline
#define TROOPER_SIZE       0x790
#define TROOPER_CLASS      0x114     // char[] class name
#define SQUAD_NEW_BITSET   0xf35c    // uint, one bit per trooper index ("new trooper" marker)
#define SQUAD_PROMO_BITSET 0xf360    // uint, one bit per trooper index ("new promotion" marker)
#define SQUAD_MAX_TROOPERS 32
#define CLASS_NUM_SLOTS    0x94      // ArmyOrg::TrooperClass: int, troopers of this class per squad
#define CLASS_SUPPLY       0x98      // int
#define CLASS_UPGRADES     0x11c     // StaticString<48>[6]
#define CLASS_UPGRADE_CNT  6
#define CLASS_MAX_UPGRADES 0x254     // int
#define SSTR_SIZE          0x34      // StaticString<48>: char[48] + hash
#define SSTR_HASH          0x30
#define HSTR_HASH          0x8       // HashedString: char* + hash
#define LIST_DATA          0x8       // List<unsigned int>: m_list
#define LIST_COUNT         0x10      //                     m_elements
static const int trooper_heap_ptrs[] = {0x6d0, 0x780};  // buffers freed by ~Trooper

#define GUI_SLOTS          0x210     // sDeploySlot** (roster + map slots)
#define GUI_NUM_SLOTS      0x218
#define GUI_DRAG_ITEM      0x220     // GUI::Item* floating card; start of the dragged sDeploySlot
#define GUI_DRAG_SOURCE    0x228
#define GUI_DRAG_ISMAP     0x230
#define GUI_DRAG_DATA      0x238
#define GUI_CUSTOMIZE_TRPR 0x268     // Trooper* shown in the customize panel
#define SLOT_IS_MAP        0x10      // byte: nonzero = map entry point slot
#define SLOT_ITEM          0x0       // GUI::Item* of the card
#define GUI_DRAG_LAYER     0x28      // GUI::Item* the floating card is attached to
#define ITEM_PARENT        0x40
#define ITEM_CHILDREN      0x48      // intrusive list head of children

typedef void  (*fn_void_gui)(BYTE *gui);
typedef void  (*fn_deploy_init)(BYTE *gui, unsigned squad, void *saved, char a, char b);
typedef BYTE *(*fn_get_trooper)(BYTE *slot);
typedef BYTE *(*fn_slot_below)(BYTE *gui);
typedef void  (*fn_delete_item)(void *mgr, void *item);
typedef void  (*fn_save)(void);
typedef BYTE *(*fn_squad_for)(BYTE *trooper);
typedef void  (*fn_cust_select)(BYTE *gui, BYTE *trooper);
typedef char  (*fn_is_customizing)(BYTE *gui);
typedef void  (*fn_touch)(BYTE *gui, BYTE *button);
typedef BYTE *(*fn_item_clone)(BYTE *item);
typedef struct { float x, y; } Vector2;
typedef void  (*fn_set_origin)(BYTE *item, Vector2 v);
typedef void  (*fn_gui_update)(BYTE *gui, int arg);
typedef BYTE *(*fn_get_class)(BYTE *lib, BYTE *className);     // ObjectLibrary::GetTrooperClass
typedef BYTE *(*fn_get_bindings)(BYTE *lib, BYTE *hashedName);  // ObjectLibrary::GetEquipmentBindings

static fn_void_gui       orig_drop;
static fn_deploy_init    orig_deploy_init;
static fn_get_trooper    GetTrooper;
static fn_slot_below     GetSlotBelowSelection;
static fn_delete_item    DeleteItem;
static fn_save           RosterSave;
static fn_squad_for      EditSquadForTrooper;
static fn_cust_select    CustomizeSelectTrooper;
static fn_is_customizing IsCustomizing;
static void            **g_pGUIManager;
static fn_touch          orig_touch;      // valid only for button != NULL (see hook_touch)
static fn_item_clone     ItemClone;
static fn_set_origin     SetLocalOrigin;
static float            *m_cursor;        // PointerState::m_cursor (x, y)
static fn_gui_update     orig_gui_update;
static fn_get_class      GetTrooperClass;        // these three are optional: without them only same-class swaps
static fn_get_bindings   GetEquipmentBindings;
static BYTE            **g_pObjectLibrary;
static int               our_drag;        // a drag started by hook_touch is in progress
static int               pending_rebuild, pending_reselect;
static unsigned          pending_squad;

// last Deploy_Init flags, reused when rebuilding the panel
static char last_init_a, last_init_b; static int have_init;

// ---------------------------------------------------------------- pattern scanning
static BYTE *text; static size_t tlen;

static BYTE *find_unique(const char *name, const char *sig) {
    int pat[160]; size_t n = 0;
    for (const char *s = sig; *s; ) {
        while (*s == ' ') s++;
        if (!*s) break;
        if (s[0] == '?') { pat[n++] = -1; s += 2; }
        else { unsigned v; sscanf(s, "%2x", &v); pat[n++] = (int)v; s += 2; }
    }
    BYTE *hit = NULL; int count = 0;
    for (size_t i = 0; i + n <= tlen; i++) {
        size_t j = 0;
        while (j < n && (pat[j] < 0 || text[i + j] == (BYTE)pat[j])) j++;
        if (j == n) { count++; hit = text + i; }
    }
    if (count != 1) { logmsg("ERROR: %s found %d times", name, count); return NULL; }
    return hit;
}

// ---------------------------------------------------------------- hooking
static void *make_hook(BYTE *target, size_t stolen, void *detour) {
    BYTE *tramp = VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) return NULL;
    memcpy(tramp, target, stolen);                         // stolen bytes have no rip-relative operands
    BYTE *j = tramp + stolen;
    j[0] = 0xFF; j[1] = 0x25; *(DWORD *)(j + 2) = 0;       // jmp [rip+0]
    *(BYTE **)(j + 6) = target + stolen;
    DWORD old;
    if (!VirtualProtect(target, stolen, PAGE_EXECUTE_READWRITE, &old)) return NULL;
    target[0] = 0xFF; target[1] = 0x25; *(DWORD *)(target + 2) = 0;
    *(void **)(target + 6) = detour;
    for (size_t k = 14; k < stolen; k++) target[k] = 0x90;
    VirtualProtect(target, stolen, old, &old);
    FlushInstructionCache(GetCurrentProcess(), target, stolen);
    return tramp;
}

// like make_hook, but the first `skip` stolen bytes are not copied into the trampoline
static void *make_hook_skip(BYTE *target, size_t stolen, size_t skip, void *detour) {
    BYTE *tramp = VirtualAlloc(NULL, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tramp) return NULL;
    memcpy(tramp, target + skip, stolen - skip);
    BYTE *j = tramp + (stolen - skip);
    j[0] = 0xFF; j[1] = 0x25; *(DWORD *)(j + 2) = 0;
    *(BYTE **)(j + 6) = target + stolen;
    DWORD old;
    if (!VirtualProtect(target, stolen, PAGE_EXECUTE_READWRITE, &old)) return NULL;
    target[0] = 0xFF; target[1] = 0x25; *(DWORD *)(target + 2) = 0;
    *(void **)(target + 6) = detour;
    VirtualProtect(target, stolen, old, &old);
    FlushInstructionCache(GetCurrentProcess(), target, stolen);
    return tramp;
}

// ---------------------------------------------------------------- reorder
static int in_mission_planning(BYTE *gui) {
    BYTE **slots = *(BYTE ***)(gui + GUI_SLOTS);
    int n = *(int *)(gui + GUI_NUM_SLOTS);
    for (int i = 0; i < n; i++)
        if (slots[i] && slots[i][SLOT_IS_MAP]) return 1;
    return 0;
}

static int trooper_index(BYTE *squad, BYTE *t) {
    int n = *(int *)(squad + SQUAD_NUM_TROOPERS);
    for (int i = 0; i < n; i++)
        if (squad + SQUAD_TROOPERS + (size_t)i * TROOPER_SIZE == t) return i;
    return -1;
}

static void swap_bits(BYTE *squad, int off, int a, int b) {
    unsigned bits = *(unsigned *)(squad + off);
    unsigned ba = (bits >> a) & 1u, bb = (bits >> b) & 1u;
    bits &= ~((1u << a) | (1u << b));
    *(unsigned *)(squad + off) = bits | (ba << b) | (bb << a);
}

// Swap two troopers in the squad (their data blocks, plus their "new trooper" and "new promotion" bits).
static void swap_troopers(BYTE *squad, int a, int b) {
    BYTE *ta = squad + SQUAD_TROOPERS + (size_t)a * TROOPER_SIZE;
    BYTE *tb = squad + SQUAD_TROOPERS + (size_t)b * TROOPER_SIZE;

    // heap pointers that point back into their own trooper are rebased after the swap
    ptrdiff_t self_a[2], self_b[2];
    for (int f = 0; f < 2; f++) {
        BYTE *pa = *(BYTE **)(ta + trooper_heap_ptrs[f]), *pb = *(BYTE **)(tb + trooper_heap_ptrs[f]);
        self_a[f] = (pa >= ta && pa < ta + TROOPER_SIZE) ? pa - ta : -1;
        self_b[f] = (pb >= tb && pb < tb + TROOPER_SIZE) ? pb - tb : -1;
    }

    static BYTE tmp[TROOPER_SIZE];
    memcpy(tmp, ta, TROOPER_SIZE);
    memcpy(ta, tb, TROOPER_SIZE);
    memcpy(tb, tmp, TROOPER_SIZE);

    for (int f = 0; f < 2; f++) {
        if (self_a[f] >= 0) *(BYTE **)(tb + trooper_heap_ptrs[f]) = tb + self_a[f];   // A now lives at b
        if (self_b[f] >= 0) *(BYTE **)(ta + trooper_heap_ptrs[f]) = ta + self_b[f];
    }

    swap_bits(squad, SQUAD_NEW_BITSET, a, b);
    swap_bits(squad, SQUAD_PROMO_BITSET, a, b);
}

static void end_drag(BYTE *gui) {
    void *item = *(void **)(gui + GUI_DRAG_ITEM);
    if (item && g_pGUIManager && *g_pGUIManager) DeleteItem(*g_pGUIManager, item);
    *(void **)(gui + GUI_DRAG_ITEM) = NULL;
    *(void **)(gui + GUI_DRAG_SOURCE) = NULL;
    *(BYTE *)(gui + GUI_DRAG_ISMAP) = 0;
    *(void **)(gui + GUI_DRAG_DATA) = NULL;
}

// Put the floating card under the mouse, with the same math Deploy_Update uses in deploy mode.
static void ghost_to_cursor(BYTE *gui) {
    BYTE *ghost = *(BYTE **)(gui + GUI_DRAG_ITEM);
    if (!ghost || !g_pGUIManager || !*g_pGUIManager) return;
    BYTE *mgr = *g_pGUIManager, *parent = *(BYTE **)(ghost + ITEM_PARENT);
    float w = (float)*(int *)(mgr + 0x10), h = (float)*(int *)(mgr + 0x14);
    Vector2 v;
    v.x = (m_cursor[0] - (float)*(int *)(mgr + 0x18)) / (float)*(int *)(mgr + 0x20) * w - w * 0.5f;
    v.y = (m_cursor[1] - (float)*(int *)(mgr + 0x1c)) / (float)*(int *)(mgr + 0x24) * h - h * 0.5f;
    if (parent) { v.x -= *(float *)(parent + 0x68); v.y -= *(float *)(parent + 0x6c); }
    SetLocalOrigin(ghost, v);
}

static void finish_drop(BYTE *gui);

static void hook_drop(BYTE *gui) {
    if (our_drag) { our_drag = 0; finish_drop(gui); end_drag(gui); return; }
    { orig_drop(gui); return; }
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
    BYTE hs[16] = {0};   // HashedString with only the hash set (that's all the lookup reads)
    *(uint32_t *)(hs + HSTR_HASH) = fnv1a(name);
    BYTE *list = GetEquipmentBindings(*g_pObjectLibrary, hs);
    *items = list ? *(const uint32_t **)(list + LIST_DATA) : NULL;
    *count = list ? *(int *)(list + LIST_COUNT) : 0;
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
static int classes_interchangeable(BYTE *src, BYTE *dst) {
    if (!GetTrooperClass || !*g_pObjectLibrary) return 0;
    BYTE *a = GetTrooperClass(*g_pObjectLibrary, src + TROOPER_CLASS);
    BYTE *b = GetTrooperClass(*g_pObjectLibrary, dst + TROOPER_CLASS);
    if (!a || !b || a == b) return 0;
    if (*(int *)(a + CLASS_NUM_SLOTS) != *(int *)(b + CLASS_NUM_SLOTS) || *(int *)(a + CLASS_SUPPLY) != *(int *)(b + CLASS_SUPPLY) ||
        *(int *)(a + CLASS_MAX_UPGRADES) != *(int *)(b + CLASS_MAX_UPGRADES)) return 0;
    for (int i = 0; i < CLASS_UPGRADE_CNT; i++) {
        int o = CLASS_UPGRADES + i * SSTR_SIZE + SSTR_HASH;
        if (*(uint32_t *)(a + o) != *(uint32_t *)(b + o)) return 0;
    }
    const uint32_t *ia, *ib; int na, nb;
    class_bindings((char *)src + TROOPER_CLASS, &ia, &na);
    class_bindings((char *)dst + TROOPER_CLASS, &ib, &nb);
    return same_set(ia, na, ib, nb);
}

// Handles the drop of a drag that hook_touch started. The caller removes the floating card.
static void finish_drop(BYTE *gui) {
    if (!have_init || in_mission_planning(gui)) return;   // Ctrl only matters when the drag starts

    ghost_to_cursor(gui);
    BYTE *src = GetTrooper(gui + GUI_DRAG_ITEM);
    BYTE *slot = GetSlotBelowSelection(gui);
    BYTE *dst = (slot && !slot[SLOT_IS_MAP]) ? GetTrooper(slot) : NULL;
    if (!src || !dst || src == dst) return;

    BYTE *squad = EditSquadForTrooper(src);
    if (!squad || squad != EditSquadForTrooper(dst)) return;
    int cross = strncmp((char *)src + TROOPER_CLASS, (char *)dst + TROOPER_CLASS, 48) != 0;
    if (cross && !classes_interchangeable(src, dst)) return;
    int from = trooper_index(squad, src), to = trooper_index(squad, dst);
    if (from < 0 || to < 0) return;

    // the customize panel's trooper, as an index, so it can follow its trooper
    BYTE *cust = *(BYTE **)(gui + GUI_CUSTOMIZE_TRPR);
    int cust_idx = cust ? trooper_index(squad, cust) : -1;

    end_drag(gui);
    swap_troopers(squad, from, to);
    if (cross) {   // each slot keeps its class: the two people trade classes along with their places
        BYTE *ca = squad + SQUAD_TROOPERS + (size_t)from * TROOPER_SIZE + TROOPER_CLASS;
        BYTE *cb = squad + SQUAD_TROOPERS + (size_t)to * TROOPER_SIZE + TROOPER_CLASS, t[SSTR_SIZE];
        memcpy(t, ca, SSTR_SIZE); memcpy(ca, cb, SSTR_SIZE); memcpy(cb, t, SSTR_SIZE);
    }
    logmsg("swapped troopers %d <-> %d in squad %u%s", from, to, *(unsigned *)(squad + SQUAD_ID),
           cross ? " (across interchangeable classes)" : "");

    if (cust_idx >= 0) {
        int ni = cust_idx == from ? to : cust_idx == to ? from : cust_idx;
        *(BYTE **)(gui + GUI_CUSTOMIZE_TRPR) = squad + SQUAD_TROOPERS + (size_t)ni * TROOPER_SIZE;
    }

    RosterSave();
    // The panel is rebuilt on the next frame, not here: we are inside the card button's
    // OnCursorUp, and rebuilding now would delete that button while its code is still running.
    pending_squad = *(unsigned *)(squad + SQUAD_ID);
    pending_reselect = cust_idx >= 0;
    pending_rebuild = 1;
}

static void do_pending_rebuild(BYTE *gui) {
    pending_rebuild = 0;
    BYTE empty_list[32] = {0};
    orig_deploy_init(gui, pending_squad, empty_list, last_init_a, last_init_b);
    if (pending_reselect && IsCustomizing(gui) && *(BYTE **)(gui + GUI_CUSTOMIZE_TRPR))
        CustomizeSelectTrooper(gui, *(BYTE **)(gui + GUI_CUSTOMIZE_TRPR));
}

// Card pressed. In customize mode (main-menu squad screen etc.) the game only selects the trooper
// and never starts a drag, so with Ctrl held we start the drag ourselves, exactly like
// Deploy_Touch1Down does in deploy mode: clone the card and attach it to the drag layer.
static void start_drag(BYTE *gui, BYTE *slot, BYTE *trooper) {
    if (*(void **)(gui + GUI_DRAG_ITEM)) end_drag(gui);
    *(BYTE **)(gui + GUI_DRAG_DATA) = trooper;
    *(BYTE **)(gui + GUI_DRAG_SOURCE) = slot;
    *(BYTE *)(gui + GUI_DRAG_ISMAP) = 0;
    BYTE *ghost = ItemClone(*(BYTE **)(slot + SLOT_ITEM));
    if (!ghost) return;
    *(BYTE **)(gui + GUI_DRAG_ITEM) = ghost;
    BYTE *layer = *(BYTE **)(gui + GUI_DRAG_LAYER);
    BYTE **node = (BYTE **)(ghost + 8);                 // [0]=owner list, [1]=next, [2]=prev
    *(BYTE **)(node[2] + 8) = node[1];                  // unlink from where Clone put it
    *(BYTE **)(node[1] + 0x10) = node[2];
    node[0] = node[1] = node[2] = (BYTE *)node;
    BYTE *head = *(BYTE **)(layer + ITEM_CHILDREN);     // append to the drag layer's children
    node[1] = head;
    node[2] = *(BYTE **)(head + 0x10);
    *(BYTE **)(head + 0x10) = (BYTE *)node;
    *(BYTE **)(node[2] + 8) = (BYTE *)node;
    node[0] = head;
    *(BYTE **)(ghost + ITEM_PARENT) = layer;
}

static void hook_touch(BYTE *gui, BYTE *button) {
    if (!button) return;                                 // the game's own first check
    int ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    int mission = in_mission_planning(gui);
    BYTE *card = *(BYTE **)(button + ITEM_PARENT), *slot = NULL;
    BYTE **slots = *(BYTE ***)(gui + GUI_SLOTS);
    for (int i = 0; i < *(int *)(gui + GUI_NUM_SLOTS); i++)
        if (slots[i] && *(BYTE **)(slots[i] + SLOT_ITEM) == card) { slot = slots[i]; break; }
    BYTE *trooper = (slot && !slot[SLOT_IS_MAP]) ? GetTrooper(slot) : NULL;
    if (!ctrl || mission || !have_init || !trooper) { orig_touch(gui, button); return; }
    start_drag(gui, slot, trooper);
    our_drag = *(void **)(gui + GUI_DRAG_ITEM) != NULL;
    ghost_to_cursor(gui);
}

// Every frame: keep our floating card under the mouse (the game only does this in deploy mode).
static void hook_gui_update(BYTE *gui, int arg) {
    if (pending_rebuild) do_pending_rebuild(gui);
    orig_gui_update(gui, arg);
    if (our_drag && *(void **)(gui + GUI_DRAG_ITEM)) ghost_to_cursor(gui);
}

static void hook_deploy_init(BYTE *gui, unsigned squad, void *saved, char a, char b) {
    last_init_a = a; last_init_b = b; have_init = 1;
    orig_deploy_init(gui, squad, saved, a, b);
}

// ---------------------------------------------------------------- setup
static int resolve(void) {
    BYTE *drop    = find_unique("Deploy_DropSelection", "40 55 53 41 56 48 8b ec 48 83 ec 70 48 8d 99 20 02 00 00 4c 8b f1 48 8b cb e8 ?? ?? ?? ?? 48 85");
    BYTE *init    = find_unique("Deploy_Init",          "48 89 5c 24 10 55 56 57 41 54 41 55 41 56 41 57 48 83 ec 70 0f 29 74 24 60 4d 8b e8 0f 29 7c 24");
    GetTrooper            = (fn_get_trooper)find_unique("sDeploySlot::GetTrooper", "48 83 ec 28 80 79 10 00 74 4e 8b 49 18 48 8b 05 ?? ?? ?? ?? 48 89 5c 24 20 48 8b 9c c8 e8 02 00");
    GetSlotBelowSelection = (fn_slot_below)find_unique("Deploy_GetDeploySlotBelowSelection", "48 89 5c 24 10 48 89 6c 24 18 48 89 74 24 20 57 41 56 41 57 48 83 ec 30 48 8b e9 0f 29 74 24 20");
    DeleteItem            = (fn_delete_item)find_unique("GUIManager::DeleteItem", "48 85 d2 0f 84 ?? ?? ?? ?? 57 48 83 ec 20 4c 8b 49 48 48 8b fa 48 89 5c 24 30 4c 8b d1 33 db 4c");
    RosterSave            = (fn_save)find_unique("Roster::Save", "48 8b c4 55 41 57 48 8d a8 48 fb ff ff 48 81 ec a8 05 00 00 48 89 70 10 48 8d 4c 24 20 48 89 78 18 4c 89 60 20 4c 89 70");
    EditSquadForTrooper   = (fn_squad_for)find_unique("Roster::EditSquadForTrooper", "48 89 5c 24 08 48 89 74 24 10 48 89 7c 24 18 8b 3d ?? ?? ?? ?? 45 33 d2 48 8b d9 85 ff 7e 49 48");
    CustomizeSelectTrooper= (fn_cust_select)find_unique("Customize_OnTrooperSelected", "48 89 6c 24 20 56 48 83 ec 20 48 8b 41 60 48 8b ea 48 8b f1 80 b8 80 00 00 00 00 0f 85 ?? ?? ??");
    IsCustomizing         = (fn_is_customizing)find_unique("Deploy_IsCustomizing", "48 89 5c 24 08 57 48 83 ec 20 48 8b 41 60 48 8b d9 80 b8 80 00 00 00 00 74 61 48 8b 41 68 80 b8");
    BYTE *touch           = find_unique("Deploy_Touch1Down", "48 85 d2 0f 84 ?? ?? ?? ?? 56 48 83 ec 30 48 8b f1 33 c0 8b 89 18 02 00 00 85 c9 0f 8e ?? ?? ??");
    ItemClone             = (fn_item_clone)find_unique("GUI::Item::Clone", "48 89 5c 24 08 57 48 83 ec 20 48 8b 01 48 8b d9 ff 50 08 4c 8b 43 40 48 8b f8 49 8b 48 40 48 85");
    SetLocalOrigin        = (fn_set_origin)find_unique("GUI::Item::SetLocalOrigin", "66 48 0f 6e ca 8b 91 9c 00 00 00 f2 0f 11 4c 24 08 f6 c2 0d 74 1b f3 0f 10 44 24 08 f3 0f 5c 41");
    // in Deploy_Update: "if (dragItem && !Deploy_IsCustomizing()) move dragItem to the cursor"
    BYTE *follow          = find_unique("Deploy_Update drag-follow", "e8 ?? ?? ?? ?? 84 c0 0f 85 ?? ?? ?? ?? 48 8b 05 ?? ?? ?? ?? 0f 57 c0 f3 0f 10 2d ?? ?? ?? ?? 0f 57 c9 f3 0f 10 35 ?? ?? ?? ??");
    BYTE *gupdate         = find_unique("GameGUI::Update", "40 53 55 56 57 41 54 48 83 ec 40 80 b9 bc 02 00 00 00 44 8b e2 4c 89 74 24 78 48 8b f9 74 71 e8");
    BYTE *mgr             = find_unique("g_pGUIManager", "49 8b 96 20 02 00 00 48 8b 0d ?? ?? ?? ?? e8 ?? ?? ?? ?? 4d 89 ae 20 02 00 00 4c 8b 6c 24 68 48");
    if (!drop || !init || !GetTrooper || !GetSlotBelowSelection || !DeleteItem || !RosterSave ||
        !EditSquadForTrooper || !CustomizeSelectTrooper || !IsCustomizing || !mgr || !touch || !ItemClone || !SetLocalOrigin || !follow || !gupdate) return 0;
    m_cursor = (float *)(follow + 31 + *(INT32 *)(follow + 27));
    g_pGUIManager = (void **)(mgr + 14 + *(INT32 *)(mgr + 10));

    // optional: cross-class swaps between interchangeable classes
    BYTE *gtc = find_unique("ObjectLibrary::GetTrooperClass", "40 57 80 3a 00 48 8d 7a 30 4c 8b 05 ?? ?? ?? ?? 75 03 83 3f 00 0f 94 c0 48 89 5c 24 10 84 c0 75");
    BYTE *geb = find_unique("ObjectLibrary::GetEquipmentBindings", "44 8b 4a 08 49 ba b3 01 00 00 00 01 00 00 4c 8b 05 ?? ?? ?? ?? 41 8b c1 c1 e8 08 48 b9 25 23 22");
    if (gtc && geb) {
        g_pObjectLibrary     = (BYTE **)(gtc + 16 + *(INT32 *)(gtc + 12));   // its "mov r8, [g_pObjectLibrary]"
        GetTrooperClass      = (fn_get_class)gtc;
        GetEquipmentBindings = (fn_get_bindings)geb;
    } else logmsg("cross-class swaps off (class lookup not found); same-class swaps still work");

    orig_deploy_init = (fn_deploy_init)make_hook(init, 14, (void *)hook_deploy_init);
    if (!orig_deploy_init) { logmsg("ERROR: Deploy_Init hook failed"); return 0; }
    orig_drop = (fn_void_gui)make_hook(drop, 19, (void *)hook_drop);
    if (!orig_drop) { logmsg("ERROR: Deploy_DropSelection hook failed"); return 0; }
    // Deploy_Touch1Down starts "test rdx,rdx / je <ret>"; hook_touch does that check itself,
    // so the trampoline only needs the following "push rsi / sub rsp,0x30".
    orig_touch = (fn_touch)make_hook_skip(touch, 14, 9, (void *)hook_touch);
    if (!orig_touch) { logmsg("ERROR: Deploy_Touch1Down hook failed"); return 0; }

    orig_gui_update = (fn_gui_update)make_hook(gupdate, 18, (void *)hook_gui_update);
    if (!orig_gui_update) { logmsg("ERROR: GameGUI::Update hook failed"); return 0; }

    // Let the floating card follow the mouse in customize mode too. In that mode the game never
    // creates a floating card itself, so this only affects drags started by hook_touch.
    static const BYTE nop6[6] = {0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00};
    DWORD old;
    if (!VirtualProtect(follow + 7, 6, PAGE_EXECUTE_READWRITE, &old)) return 0;
    memcpy(follow + 7, nop6, 6);
    VirtualProtect(follow + 7, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), follow + 7, 6);
    return 1;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID r) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(inst);
    if (!winmm_load()) return FALSE;   // without the real winmm the game's audio can't work

    char path[MAX_PATH]; GetModuleFileNameA(inst, path, MAX_PATH);
    char *s = strrchr(path, '\\'); if (s) strcpy(s + 1, "squad_reorder_log.txt");
    logf = fopen(path, "w");
    logmsg("DK2 Squad Reorder loaded");

    BYTE *base = (BYTE *)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++)
        if (!memcmp(sec[i].Name, ".text", 5)) { text = base + sec[i].VirtualAddress; tlen = sec[i].Misc.VirtualSize; }
    if (!text) { logmsg("ERROR: not running inside the game (.text not found)"); return TRUE; }

    logmsg(resolve() ? "OK: Ctrl + drag a trooper onto another of the same (or an interchangeable) class to swap them"
                     : "Disabled: game code changed (update?) - nothing was patched");
    return TRUE;
}
