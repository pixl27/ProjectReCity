# Fiche de conception — Étape 2 : hooks xmem, replis (a) et (b), trace retail

Dec 18, 2026 · @Charles

Cette fiche fixe trois interfaces de l’Étape 2, codée seulement après les rapports de l’Étape 1 : les hooks de `xmem.cpp`, le branchement des deux replis, et la trace qui remplace `S_req` = 4 Gio. Avec `RECITY_CVW=0` (défaut), le comportement de `gta6rt` au commit `37b07b9` reste identique octet pour octet.

## 1. Hooks de xmem.cpp

`xmem.cpp` signale trois événements, toujours **après** que l’opération Windows a réussi, sous `g_phys_mutex`, dans l’ordre où elles se produisent. Sans hooks posés, aucun chemin de code existant ne change.

### Interface (nouvel en-tête `shims/xmem_hooks.h`, sans Vulkan)

```cpp
namespace rt::xmem {
using SectionId = std::uint64_t;  // > 0, jamais réutilisé dans le processus

struct SectionEvent {
    enum Kind : std::uint8_t { created, released } kind;
    SectionId id;
    void* scratch;                 // vue linéaire de toute la section (Section::scratch)
    std::uint64_t bytes;           // count * 64 Kio
    std::uint64_t attributes;      // mot d'attributs de XMemAllocatePhysicalPages, non décodé
};
struct MapEvent {
    std::uintptr_t va;             // aligné sur 64 Kio
    SectionId section;
    std::uint64_t offset;          // offset de la page dans la section
    std::uintptr_t window_base;    // fenêtre XMemVirtualAlloc qui contient va (find_window)
    std::uint64_t window_bytes;
    std::uint32_t protect;         // view_protect(fenêtre)
};
struct UnmapEvent { std::uintptr_t va; SectionId section; std::uint64_t offset; };

struct Hooks {
    void (*on_section)(const SectionEvent&) noexcept;
    void (*on_map)(const MapEvent&) noexcept;
    void (*on_unmap)(const UnmapEvent&) noexcept;
};

bool set_hooks(const Hooks* hooks);        // false si RECITY_CVW != 1 ou si déjà posés
void release_section_done(SectionId id);  // libère scratch + handle différés (voir released)
bool set_graphic_range(std::uintptr_t lo, std::uintptr_t hi);  // placement, avant le premier appel XMem du titre
}
```

### Quand chaque hook est appelé

| Hook | Point d’appel dans `xmem.cpp` | Garantie |
| --- | --- | --- |
| `on_section(created)` | `XMemAllocatePhysicalPages`, après création de la `Section` et engagement complet de `scratch` (`VirtualAlloc(MEM_COMMIT)`, drapeau `COMMIT_FIRST` de l’Étape 1). | Une fois par section. Toutes ses pages sont engagées. |
| `on_section(released)` | Quand la dernière référence à la `Section` tombe (pages libérées et plus aucune vue mappée). | Aucun `on_map` ne cite plus cette section. En mode CVW, le destructeur **ne démappe pas** `scratch` et ne ferme pas le handle : il les garde jusqu’à `release_section_done(id)`, appelée par le device quand le GPU n’y accède plus. |
| `on_map` | `map_page`, après le `MapViewOfFile3` réussi. Couvre `XMemMapPhysicalPages` et `XMemMapPhysicalPagesScatter`. | Un appel par page. Un remappage produit `on_unmap` puis `on_map` (ordre de `map_page`). |
| `on_unmap` | `unmap_page`, après `UnmapViewOfFile2` réussi. Couvre un tableau nul, une entrée 0 et le démappage implicite d’un remappage. | Un appel par page qui était mappée ; rien pour une page déjà vide. |

Un échec en cours de lot laisse les pages précédentes mappées, comme aujourd’hui : leurs `on_map` ont déjà été émis, donc l’état vu par le device reste exact.

### Pose tardive

Le device est créé après les premières allocations XMem (arrêts 6 et 7 de la chaîne de boot). `set_hooks` rejoue donc l’état sous `g_phys_mutex` avant de rendre la main : un `on_section(created)` par section vivante, puis un `on_map` par entrée de `g_mapped`. Aucun événement ne peut s’intercaler.

### Placement

`set_graphic_range(lo, hi)` est appelée par `main.cpp` au démarrage, avant le `Loader`, avec les bornes lues dans le plan mémoire (section 2). Ensuite, un `XMemVirtualAlloc` à adresse nulle qui réserve une fenêtre de pages physiques, un placeholder ou une plage avec bits `PAGE_GRAPHICS_*` est placé dans `[lo, hi)` par `MEM_ADDRESS_REQUIREMENTS`. Une adresse imposée hors de cette plage est acceptée comme aujourd’hui et comptée dans la trace (section 3).

### Règles pour les implémentations de hooks

- Ordre des verrous : `g_phys_mutex` puis le verrou de `ConsoleVaWindow`, jamais l’inverse. Le device n’appelle aucune fonction `rt::xmem` en tenant son propre verrou.
- Un hook n’appelle aucune fonction XMem, n’attend pas le GPU, ne lève pas d’exception (`noexcept` : une exception arrête le processus). Il ne fait que mettre à jour la table et mettre des liaisons en attente.

### Garantie avec `RECITY_CVW=0` (défaut)

- `set_hooks` et `set_graphic_range` rendent `false` et ne modifient rien.
- Chaque point d’appel est `if (const Hooks* h = g_hooks.load(std::memory_order_acquire))` ; le pointeur reste nul.
- Engagement complet, libération différée et placement dépendent du même drapeau, lu une fois.
- Vérification : `xmem_test` et les 264 ctests passent sans modification ; un nouveau `xmem_hooks_test` vérifie le refus sans `RECITY_CVW=1`, l’ordre des événements, le rejeu de `set_hooks` et la libération différée.

**Cas non couvert** : une fenêtre libérée par `kernel32!VirtualFree`, que le shim ne voit pas (`record_window` remplace alors la fenêtre). Aucun hook n’est émis ; la trace de la section 3 compte ces remplacements pour savoir s’il faut le traiter.

## 2. Branchement des replis (a) et (b)

Le plan mémoire est décidé une fois, avant la boucle du jeu, à partir du rapport de l’Étape 1. `arena_size.h` traduit ce plan en tailles ; `ConsoleVaWindow` traduit les hooks en liaisons. (a) change le **stockage** derrière une page, (b) change la **forme** de la fenêtre : les deux se combinent.

### Source du plan

- `make_game.py` lance `vk_memory_probe` une fois (étape `pipelines`, comme `vk_pipeline_check`) et écrit `<work>/memplan.json` : le rapport et la décision de `decide_memory_plan`, promue de `runtime/test/memprobe/` vers `runtime/src/memory_plan.h` sans changement.
- `main.cpp` le lit si `RECITY_CVW=1`. Si le fichier manque, ou si `vendorID`, `deviceID` ou la version du pilote diffèrent du GPU courant, il écrit `[rt] cvw: plan absent ou périmé, RECITY_CVW ignoré` et continue en mode actuel.

### Ajouts à `runtime/src/arena_size.h`

`decide_arena_size`, les constantes `kArena*` et `arena_size_test` restent intacts : ils servent toujours quand le chemin est `off`. Ajouts, toujours sans Windows :

```cpp
enum class CvwPath : std::uint8_t { off, plan_a, a_sparse, a_nonsparse };
struct CvwAddressing {
    bool segmented = false;
    VkDeviceSize window_bytes = 0;    // contigu : taille de la CVW
    VkDeviceSize segment_bytes = 0;   // segmenté : taille d'un segment
    VkDeviceSize segment_stride = 0;  // segmenté : pas entre deux segments = segment_bytes / 2
    std::uint32_t segment_count = 1;
};
struct CvwLayout {
    CvwPath path = CvwPath::off;
    CvwAddressing addressing;
    VkDeviceSize s_eff = 0, s_req = 0;
    VkDeviceSize va_limit = 0;        // borne haute de set_graphic_range
    std::uint32_t flags = 0;          // TRUNC32, POISON, IMG4G, ALLOC_BUDGET, BIND_SLOW, COMMIT_FIRST
};
CvwLayout decide_cvw_layout(const MemoryPlan& plan, const ArenaLimits& limits, VkDeviceSize s_req);
```

| Cas | Règle de `decide_cvw_layout` |
| --- | --- |
| Contigu (pas de (b)) | `window_bytes = s_eff` arrondi à 64 Kio ; `va_limit = window_bytes` ; `heap_base` (push constants, mots 32–33) = adresse BDA de la CVW. Contrat du traducteur inchangé. |
| Segmenté (b) | `segment_bytes` = plus grande puissance de 2 ≤ `min(2 Gio, s_eff)` ; `segment_stride = segment_bytes / 2` ; `va_limit = s_req` arrondi au pas ; `segment_count = va_limit / segment_stride`. Chaque segment est un buffer sparse de `segment_bytes`, qui couvre les VA `[k × pas, k × pas + segment_bytes)`. |
| Chemin (a) non sparse | Les segments ou la CVW sont des buffers ordinaires sous-alloués ; pas de liaison sparse. |
| `ALLOC_BUDGET` | Le budget transmis à `ConsoleVaWindow` vaut `maxMemoryAllocationCount − 256` (marge pour les images et le reste du device). |

**Mode segmenté : impact sur le traducteur.** Les mots 32–33 ne portent plus une base mais l’adresse BDA d’une table de `segment_count` adresses 64 bits. Le traducteur, avec `--segmented-va <log2 pas>`, remplace `heap_base + va` par `table[va >> log2 pas] + (va & (pas − 1))`. Le décalage est écrit dans `spirv/index.json` ; s’il diffère de celui du layout, le device refuse la CVW et repasse en mode actuel. Le corpus est retraduit par `make_game.py` : aucun shader n’est modifié à la main.

### `ConsoleVaWindow` : de prototype à composant

Le prototype de l’Étape 1 est promu dans `runtime/src/console_va_window.h`, avec le même contrat testé (C-01 à C-14). Deux ajouts seulement :

- Le constructeur prend un `CvwLayout`. `flush()` émet une liaison par buffer cible : en contigu, la page `va` va à l’offset `va` de la CVW ; en segmenté, au segment `k = va >> log2 pas` (offset `va − k × pas`) et, si `k > 0`, au segment `k − 1` (offset `va − (k − 1) × pas`).
- `Backing` porte un genre : `import` (plan A), `shadow` (repli (a)), `layer` (ressources de la couche), `zero`.

Adaptateur des hooks (dans `d3d12_vulkan_device.cpp`, pas dans `xmem.cpp`) :

| Hook | Plan A | Repli (a) |
| --- | --- | --- |
| `on_section(created)` | Importer `scratch` (tronçons de 4 Gio − 64 Kio si `TRUNC32`), `register_backing`. | Réserver une tranche device-local de même taille dans un pool (< 4 Gio si `IMG4G`), marquer toutes ses pages sales. |
| `on_map` | `reserve(window_base, window_bytes)` (idempotent), puis `map(va, 1, section + offset)`. | Idem, vers la tranche. |
| `on_unmap` | `unmap(va, 1)`. | Idem. |
| `on_section(released)` | Libérer l’import après la valeur timeline de la dernière soumission, puis `release_section_done`. | Idem pour la tranche. |

`flush()` est appelé au début de chaque `ExecuteCommandLists`, et la soumission attend le sémaphore timeline des liaisons.

### Repli (a) : copie et protection en écriture

Deux fonctions de plus dans `xmem_hooks.h`, appelées par le device (sens device → xmem, donc sans tenir le verrou de `ConsoleVaWindow`) :

```cpp
struct DirtyPage { SectionId section; std::uint64_t offset; };
std::size_t cvw_take_dirty(DirtyPage* out, std::size_t max);  // pages écrites depuis leur protection
void cvw_write_protect(SectionId section, std::uint64_t offset); // toutes les vues CPU de la page en lecture seule
```

- `xmem` tient, en mode CVW seulement, un index page → VA (une page peut être mappée à plusieurs VA) et un bitmap atomique de pages sales indexé par numéro de page (2^21 cases, 256 Kio).
- Le gestionnaire d’exceptions existant (`physical_page_fault`) traite d’abord une écriture sur une page protégée : il met le bit, rend la protection d’origine à toutes les vues de la page et reprend l’exécution.
- À chaque soumission, dans cet ordre : `cvw_take_dirty` ; `cvw_write_protect` sur chaque page ; **puis** copie `scratch` → staging → tranche. Une écriture du jeu pendant la copie refait faute et repasse la page en sale : aucune écriture n’est perdue.
- GPU → CPU : après la fence, la couche recopie tranche → `scratch` pour les plages qu’elle sait écrites (destinations de copie, `ResolveQueryData`, UAV de ressources placées sur des VA du jeu).
- **Limite connue** : une écriture shader par BDA à une adresse arbitraire d’une page du jeu n’est pas relue côté CPU. `RECITY_CVW_VERIFY=1` compare à chaque fence les sommes de contrôle de toutes les tranches et de `scratch`, et logge les pages divergentes (diagnostic lent, pas un mode de jeu).

## 3. Trace retail pour mesurer F

F est l'espace d'adresses GPU que la fenêtre doit couvrir : les fenêtres graphiques du jeu plus l'arène de la couche, au pic. Il se mesure en mode actuel (`RECITY_CVW=0`) avec la trace existante `gta6rt --run --trace FILE`, enrichie de quatre événements. Elle ne contient que des tailles et des compteurs : aucune adresse, aucun octet de l'exécutable.

### Formule

```latex
F = \max_t W_{graph}(t) + \max_t L(t) \qquad S_{req} = \max\left(4\,\text{Gio},\ \lceil 1{,}25 \times F \rceil_{\text{Gio}},\ E_{fix}\right)
```

- W\_graph : somme des tailles des fenêtres graphiques vivantes (réservations de pages physiques, placeholders, bits `PAGE_GRAPHICS_*`).
- L : `peak_end` de l'arène D3D12 (déjà calculé par `report_arena`).
- E\_fix : fin de la plus haute adresse imposée par le jeu hors placement, arrondie au Gio supérieur ; la fenêtre doit la couvrir.
- Additionner les deux pics surestime F (ils peuvent être décalés dans le temps) : c'est voulu, l'erreur va du côté sûr.

### Événements ajoutés à la trace

| `kind` | Émis | Champs |
| --- | --- | --- |
| `xmem_window` | À chaque `XMemVirtualAlloc` qui crée ou remplace une fenêtre, et à chaque remplacement par `record_window` d'une fenêtre que le shim n'a pas vue libérer. | `op` (`reserve`, `replace`, `superseded`), `size`, `graphic` (bool), `fixed` (bool : adresse imposée hors d'une fenêtre rendue par le shim), `fixed_end_gib` (si `fixed`) |
| `xmem_pages` | À chaque `XMemAllocatePhysicalPages` et `XMemFreePhysicalPages` réussi. | `op` (`alloc`, `free`), `bytes`, `attributes` |
| `xmem_footprint` | Toutes les 10 s, à chaque nouveau pic (au plus 1 par seconde) et à la sortie. | `graphic_live`, `graphic_peak`, `phys_live`, `phys_peak`, `mapped_peak`, `fixed_max_end_gib`, `map_calls`, `unmap_calls`, `superseded`, `presents` |
| `d3d12_arena` | Toutes les 10 s et à la libération du device. | `peak_end`, `peak_in_use`, `by_use` (`buffer`, `descriptor_heap`, `shader`, `heap`), `failures` |

`presents` compte les `PresentX` réussis : il dit jusqu'où le run est allé. Les tailles sont en hexadécimal, comme les événements `xmem_*` existants.

### Rapport dérivé

Un nouvel outil `tools/trace_footprint.py` (bibliothèque standard, `python -I`) lit la trace et écrit `trace_footprint.json` :

```json
{"schema":1,"game_version":"1.0.2.1","runtime_commit":"<sha>","trace_sha256":"<sha>",
 "run":{"duration_s":412.0,"presents":0,"last_kind":"exception"},
 "graphic_peak":0,"layer_arena_peak_end":0,"phys_peak":0,"fixed_max_end_gib":null,"superseded":0,
 "F":0,"S_req":4294967296,"complete":false}
```

### Règles d'usage

- `complete` est vrai seulement si `presents` ≥ 600 (10 s à 60 images/s). Sinon F est une borne basse : elle peut relever `S_req`, jamais la baisser sous 4 Gio.
- `S_req` publié = le maximum des `S_req` de tous les rapports. Les décisions de l'Étape 1 sont recalculées avec `decide_memory_plan` sans relancer les sondes ; augmenter `S_req` ne peut qu'ajouter le repli (b).
- `phys_peak` sert aussi de contrôle : s'il dépasse le `max_import_total` mesuré par P-14 sur une machine, le plan A n'y est pas tenable et cette machine passe au repli (a).
- Un `superseded` non nul signale le cas non couvert de la section 1 et doit être traité avant l'activation par défaut de la CVW.
- Le rapport ne cite ni adresse ni octet de l'exécutable : il peut être publié dans une issue. La trace brute reste sur la machine du joueur, comme toute trace `--trace` (AGENTS.md, « No game data »).
