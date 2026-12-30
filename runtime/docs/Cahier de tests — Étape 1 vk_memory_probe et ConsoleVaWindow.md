# Cahier de tests — Étape 1 : vk\_memory\_probe et ConsoleVaWindow

Dec 18, 2026 · @Charles

## Objet et périmètre

L’Étape 1 décide, pour chaque triplet GPU · pilote · OS (ou Wine), lequel des trois chemins mémoire de la fenêtre VA console (CVW) sera construit à l’Étape 2 : plan A (zéro copie), repli (a) (copie device-local) ou repli (b) (adressage segmenté), (a) et (b) pouvant se combiner. Elle ne change aucun comportement de `gta6rt`.

Référence : ProjectReCity au commit `37b07b9`. Le cahier couvre trois livrables :

- `vk_memory_probe` : un exécutable qui mesure les capacités Vulkan et Windows, un cas par processus enfant (cas P-01 à P-14).
- `ConsoleVaWindow` : un prototype en C++ pur de la table VA → stockage, testé sur CPU (cas C-01 à C-14).
- `decide_memory_plan` : une fonction pure qui transforme un rapport de sonde en décision, testée sur rapports synthétiques (cas D-01 à D-10).

### Règle de non-modification du code de production

- Tout le code nouveau vit sous `runtime/test/memprobe/`, avec son propre `CMakeLists.txt`, construit à part : `cmake -S runtime/test/memprobe -B build/memprobe`.
- Aucun fichier existant n’est modifié, y compris `runtime/CMakeLists.txt`. Les en-têtes de production peuvent être inclus en lecture seule s’ils ne dépendent ni de Windows ni de Vulkan (par exemple `src/arena_size.h`) ; aucun `.cpp` de `shims/` n’est compilé.
- `ConsoleVaWindow` reste un prototype de test : il n’est lié ni à `gta6rt` ni aux shims. Son passage en production relève de l’Étape 2.
- Contrôle automatique en CI : `git diff --name-only <base>...HEAD -- runtime/src runtime/shims runtime/CMakeLists.txt make_game.py tools` doit être vide. Sinon, la pull request est refusée.
- Les seules écritures sur disque sont des fichiers temporaires sous `%TEMP%\recity_memprobe\<pid>` (supprimés à la fin) et le rapport JSON demandé par `--out`, qui doit être hors du dépôt, ou dans `gpu-test-results/` pour un rapport publié.

## Banc de test : parent, enfants, rapport

Chaque cas de sonde tourne dans un processus enfant neuf, avec son propre `VkInstance`, trois fois de suite. Raison : sur le pilote NVIDIA Linux 610.57.04, un seul import refusé fait échouer toutes les allocations suivantes du même `VkInstance` ([rapport NVIDIA](https://forums.developer.nvidia.com/t/vulkan-one-refused-vk-ext-external-memory-host-import-makes-every-later-vkallocatememory-on-the-vkinstance-fail-610-57-04/385900)). Un cas ne doit donc jamais contaminer le suivant.

### Ligne de commande

- Parent : `vk_memory_probe --out <rapport.json> [--gpu <index>] [--cases P-01,P-04,…] [--runs 3] [--required-window <GiB>] [--allow-large]`
- Enfant (lancé par le parent, jamais à la main) : `vk_memory_probe --child <cas> --gpu <index> --seed <n>`
- `--allow-large` autorise les cas qui demandent plus de 4 Gio de RAM (P-05 grande taille, P-12, P-14). Sans lui, ces cas rendent `SKIPPED_RESOURCE`.

### Codes de sortie de l'enfant

| Code | Verdict | Sens |
| --- | --- | --- |
| 0 | `PASS` | Toutes les vérifications du cas sont exactes. |
| 1 | `FAIL` | Le cas s'exécute mais une vérification échoue (donnée fausse, appel refusé alors qu'il est censé réussir). |
| 2 | `UNSUPPORTED` | Extension, fonctionnalité ou limite absente : le cas ne peut pas s'exécuter. |
| 3 | `SETUP_ERROR` | Erreur du banc lui-même (pas de GPU, shader de test absent, `VkInstance` impossible). |
| 4 | `SKIPPED_RESOURCE` | RAM ou VRAM insuffisante, ou `--allow-large` absent. |
| Autre code, exception, délai dépassé | `CRASH` | Le parent tue l'enfant après 30 s (180 s pour P-05, P-12, P-13, P-14). |

### Stabilité

- Un cas est **stable** si ses 3 exécutions donnent le même verdict. Sinon il est noté `UNSTABLE`.
- Pour la décision, `UNSTABLE`, `CRASH` et `SETUP_ERROR` valent `FAIL`. Un `SETUP_ERROR` invalide en plus tout le rapport : il faut corriger le banc et relancer.
- Les valeurs mesurées (tailles, latences) reprennent le minimum des tailles et la médiane des latences sur les exécutions.

### Sortie de l'enfant

Une seule ligne JSON sur `stdout`, puis le code de sortie. Le parent ignore toute autre sortie (le `stderr` est gardé dans le rapport, tronqué à 4 Kio).

```json
{"case":"P-04","run":2,"verdict":"PASS","values":{"bytes":67108864,"memory_type_bits":"0x0c"},"checks":[{"name":"cpu_to_gpu_copy","ok":true},{"name":"gpu_to_cpu_bda","ok":true}],"vk_results":{"vkAllocateMemory":0}}
```

### Rapport du parent

Fichier `gpu-test-results/<GPU>-memprobe.json`, schéma version 1 :

- `device` : nom, `vendorID`, `deviceID`, version du pilote décodée selon le fournisseur, OS et build ;
- `wine` (si détecté par `wine_get_version` dans `ntdll`) : version, valeur de `vm.overcommit_memory` lue par le script de lancement et transmise par `RECITY_PROBE_OVERCOMMIT` ;
- `cases` : pour chaque cas, les 3 exécutions brutes et le verdict consolidé ;
- `decision` : le résultat de `decide_memory_plan` (plan, repli segmenté oui ou non, drapeaux, `S_eff`), plus la version du cahier qui l'a produit.

### Données de test

- Motif : `xorshift64` initialisé par `seed ^ offset_en_octets`, écrit par mots de 64 bits. Une erreur indique son offset, la valeur attendue et la valeur lue.
- Accès GPU de deux façons, car le traducteur utilise l'adressage par adresse de buffer (BDA) : une copie `vkCmdCopyBuffer` (moteur de copie) et un shader de calcul GLSL qui lit et écrit par `GL_EXT_buffer_reference` à `heap_base + va`. Les shaders sont compilés à la construction depuis `runtime/test/memprobe/glsl/`.
- Toute écriture GPU destinée au CPU est suivie d'une barrière `SHADER_WRITE → HOST_READ`, puis d'une attente de fence, avant la relecture CPU.

## Cas de sonde vk\_memory\_probe

Quinze cas (P-01 à P-14, plus P-04b). Cinq d’entre eux alimentent les quatre portes qui décident du plan, LOW4G, IMP, SPR et SPI (marqués **porte**) ; les dix autres posent des drapeaux ou mesurent des tailles. Chaque cas indique ce qui le fait passer ; tout le reste est `FAIL`.

| Cas | Rôle | Procédure | `PASS` si | Valeurs enregistrées |
| --- | --- | --- | --- | --- |
| P-01 Capacités | Mesure | Interroge extensions, fonctionnalités et limites. Ne crée aucune ressource. | `VkInstance` et `VkDevice` créés. Les champs absents valent `null`. | `VK_EXT_external_memory_host`, `minImportedHostPointerAlignment`, `sparseBinding`, `sparseResidencyBuffer`, `sparseResidencyAliased`, `residencyNonResidentStrict`, `bufferDeviceAddress`, `maxBufferSize`, `sparseAddressSpaceSize`, `maxMemoryAllocationSize`, `maxMemoryAllocationCount`, tas mémoire |
| P-02 Réservation CPU | **Porte** `LOW4G`, mesure `S_cpu` | `VirtualAlloc2(MEM_RESERVE \| MEM_RESERVE_PLACEHOLDER)` avec `MEM_ADDRESS_REQUIREMENTS.HighestEndingAddress`. Recherche par dichotomie, au pas de 64 Kio, de la plus grande plage contiguë sous 4 Gio, puis sous `min(maxBufferSize, sparseAddressSpaceSize)`. Libère tout. Sans Vulkan. | Plage sous 4 Gio d’au moins 512 Mio. | `low4g_bytes`, `S_cpu`, adresse de début de chaque plage |
| P-03 Import VirtualAlloc | Mesure (référence) | 64 Mio par `VirtualAlloc(MEM_COMMIT)`. `vkGetMemoryHostPointerPropertiesEXT`, puis import, buffer lié, motif CPU → copie GPU → relecture, puis écriture GPU par BDA → lecture CPU. | `memoryTypeBits` non nul et les 2 vérifications exactes. | `memory_type_bits`, type choisi |
| P-04 Import d’une vue de section | **Porte** `IMP` | `CreateFileMappingW(SEC_RESERVE)` de 64 Mio, vue linéaire `MapViewOfFile`, engagement complet par `VirtualAlloc(MEM_COMMIT)` sur la vue, puis import (même schéma que `xmem.cpp`). Seconde vue CPU de 64 Kio par `MapViewOfFile3(MEM_REPLACE_PLACEHOLDER)` dans un placeholder. | Écriture CPU par la seconde vue lue exacte par le GPU via l’import, et écriture GPU lue exacte par la seconde vue. | idem P-03 |
| P-04b Import sans engagement | Mesure (informative) | Comme P-04, sans `MEM_COMMIT`. Toujours dans un enfant à part. | Toujours `PASS` s’il ne plante pas. Le résultat est une valeur. | `import_uncommitted` : `ok`, `refused` ou `crash` |
| P-05 Taille d’import | Drapeau `TRUNC32` | Imports de 1 Gio, 3,75 Gio, puis 4 Gio + 64 Kio (ce dernier avec `--allow-large`). Valeur témoin dans les 64 derniers Kio, relue par copie GPU. | Les imports de 1 et 3,75 Gio sont exacts. | `trunc32` = vrai si le témoin de 4 Gio + 64 Kio est faux alors que l’import a rendu `VK_SUCCESS` |
| P-06 Taille max d’un buffer sparse | Mesure `S_gpu` | `vkCreateBuffer(SPARSE_BINDING \| SPARSE_RESIDENCY)` par dichotomie, au pas de 64 Kio, à partir de `min(maxBufferSize, sparseAddressSpaceSize)`. Sur la taille retenue, lie une page device-local à l’offset 0 et une à la fin, écrit et relit par BDA. | Au moins un buffer de 256 Mio fonctionne de bout en bout. | `S_gpu` = plus grande taille vérifiée de bout en bout |
| P-07 Sparse device-local | **Porte** `SPR` | Buffer sparse de 1 Gio. 256 pages device-local liées à des offsets dispersés (graine fixe), plus une page zéro liée en alias sur 16 offsets. Écriture et lecture par BDA à `heap_base + va`. Délier puis relier 64 pages ailleurs. | Toutes les pages relues exactes, la page zéro lue à 0, état final conforme après relien. | — |
| P-08 Requête sparse + import | **Porte** `SPI` (1/2) | `vkGetPhysicalDeviceExternalBufferProperties` avec flags sparse (`BINDING`, `RESIDENCY`, `ALIASED`), tous les usages de la CVW et `HOST_ALLOCATION`. Puis `vkCreateBuffer` avec `VkExternalMemoryBufferCreateInfo`. | `IMPORTABLE` dans `externalMemoryFeatures`, et création réussie. | `external_memory_features` |
| P-09 Sparse + import de bout en bout | **Porte** `SPI` (2/2) | Buffer de P-08 (1 Gio). Section de 64 Mio importée comme en P-04. 64 pages liées à des VA dispersées. Écriture CPU par les vues titre → lecture GPU par BDA. Écriture GPU → lecture CPU après fence. Remappage d’une page à une autre VA. Une page liée à deux VA (alias). | Toutes les vérifications exactes, y compris alias et remappage. | — |
| P-10 Latence de liaison | Drapeau `BIND_SLOW` | Lots de 1, 64 et 1024 liaisons, 200 répétitions. Temps mesuré de l’appel `vkQueueBindSparse` jusqu’au signal du sémaphore timeline. | Toujours `PASS` si P-07 passe (sinon `UNSUPPORTED`). | p50 et p95 par taille de lot ; `bind_slow` si p95 d’un lot de 64 > 2 ms |
| P-11 Contamination après refus | Drapeau `POISON` | Dans un enfant : import volontairement invalide (vue d’un fichier réel mappé en lecture seule, plus un pointeur non aligné), puis allocation device-local de 1 Mio sur le même `VkInstance`. | Toujours `PASS` s’il ne plante pas. | `poison` = vrai si l’allocation de 1 Mio échoue |
| P-12 Images au-delà de 4 Gio | Drapeau `IMG4G` | Avec `--allow-large` : une allocation device-local de 4,5 Gio, 18 images de 256 Mio liées en suivant, chacune remplie d’une valeur propre puis relue (reproduction du [bug NVIDIA 617.42](https://forums.developer.nvidia.com/t/vulkan-windows-617-42-rtx-5080-images-bound-at-offset-4-gb-in-one-vkdevicememory-alias-memory-4-gb-lower/385453)). | Toujours `PASS` s’il ne plante pas. | `img4g` = vrai si une image relit la valeur d’une autre |
| P-13 Budget d’allocations | Drapeau `ALLOC_BUDGET` | Imports successifs de 64 Kio (sections distinctes) jusqu’à l’échec ou 8192. | Toujours `PASS` s’il ne plante pas. | `max_live_allocations` ; drapeau si < 2048 |
| P-14 Volume importable total | Mesure (manuelle) | Avec `--allow-large` : imports de 1 Gio jusqu’à l’échec ou 75 % de la RAM physique. | Toujours `PASS` s’il ne plante pas. | `max_import_total` en octets et en % de la RAM |

Deux sources motivent P-05 et P-14 : un rapport sur le pilote NVIDIA Windows 576.02 décrit un import de 7 Go dont seuls 3 Go restent accessibles, sans erreur ; le même fil évoque une limite de 50 % de la RAM mappable vers le GPU, non confirmée ([fil NVIDIA](https://forums.developer.nvidia.com/t/vulkan-memory-import-size-truncated-on-windows/331810)).

## Tests ConsoleVaWindow

`ConsoleVaWindow` est testé sur CPU seul, sans GPU ni Windows : les tests tournent dans les jobs Linux et Windows existants, lancés par `ctest --test-dir build/memprobe`. Le prototype produit des listes de liaisons sous forme de structures simples, que les tests rejouent dans un simulateur de mémoire.

### Interface testée (prototype)

```cpp
struct Backing { uint32_t id; uint64_t offset; };          // id 0 = page zéro
enum class Kind { title, layer, descriptor_low4g };
class ConsoleVaWindow {
public:
    ConsoleVaWindow(uint64_t window_bytes, uint32_t allocation_budget);
    Result reserve(uint64_t va, uint64_t bytes, Kind kind);
    Result map(uint64_t va, uint64_t pages, Backing first);   // pages de 64 Kio, stockage contigu
    Result unmap(uint64_t va, uint64_t pages);               // retour à la page zéro
    Result release(uint64_t va);                             // fin de réservation
    Backing resolve(uint64_t va) const;                      // état après application des liaisons en attente
    std::vector<Bind> flush();                               // liaisons fusionnées, dans l'ordre
    Result register_backing(uint32_t id, uint64_t bytes);    // un import ou un pool = une allocation
};
```

### Cas

| Cas | Vérifie | Résultat attendu |
| --- | --- | --- |
| C-01 Alignement | `reserve`, `map`, `unmap` avec une VA ou une taille non multiple de 64 Kio. | `Result::misaligned`, état inchangé (comparaison de `resolve` sur toute la fenêtre avant et après). |
| C-02 Bornes | `va + bytes > window_bytes`, et dépassement de capacité sur 64 bits (`va = 2^64 − 64 Kio`). | `Result::out_of_window`, état inchangé. |
| C-03 Mappage simple | `map` de 16 pages, puis `resolve` de chaque page et des pages voisines. | Les 16 pages rendent leur stockage et leur offset ; les voisines rendent la page zéro. |
| C-04 Remappage | La même VA mappée deux fois dans un lot, vers deux stockages. | `resolve` rend le second ; `flush` ne contient qu’une liaison par page. |
| C-05 Alias | Une page de stockage mappée à deux VA. | Deux liaisons ; les deux VA rendent le même `Backing`. |
| C-06 Unmap | `unmap` d’une partie d’une plage mappée. | Les pages démappées rendent la page zéro ; `flush` contient leurs liaisons vers la page zéro. |
| C-07 Fusion | 64 pages contiguës sur un stockage contigu, puis 64 pages en damier. | Une seule liaison de 4 Mio dans le premier cas ; 64 liaisons dans le second. |
| C-08 Modèle de référence | 100 000 opérations aléatoires (graine fixe, 5 graines) comparées à un modèle naïf (un tableau page → stockage). Après chaque `flush`, rejouer les liaisons dans le simulateur. | Simulateur, modèle et `resolve` identiques page par page, à chaque `flush`. |
| C-09 Contrainte 4 Gio | `reserve(Kind::descriptor_low4g)` qui finit au-delà de `0x1_0000_0000`. | `Result::above_4g` ; la même plage passe avec `Kind::layer`. |
| C-10 Chevauchement | Deux réservations qui se chevauchent ; `map` hors de toute réservation. | `Result::overlap` et `Result::not_reserved`. |
| C-11 Mode segmenté (repli b) | Segments de 2 Gio démarrant tous les 1 Gio. Pour 1 000 000 d’accès `[va, va + len)` avec `len < 1 Gio`, choisir le segment `va >> 30`. Compter les liaisons par page. | L’accès est toujours entièrement dans le segment choisi. Chaque page est liée dans 2 segments, sauf celles du premier Gio (1 seul). |
| C-12 Budget d’allocations | `register_backing` au-delà de `allocation_budget`. | `Result::allocation_budget`, rien n’est enregistré. |
| C-13 Libération | `release` d’une réservation encore mappée, puis `resolve` dedans. | Liaisons vers la page zéro émises, puis `Result::not_reserved` pour tout `map` ultérieur. |
| C-14 Coût | 65 536 changements de page puis un `flush`. | Mesure informative (pas de seuil bloquant). Une alerte est écrite si le temps dépasse 50 ms sur le runner CI. |

C-08 est le test principal : il est le seul à garantir qu’une suite quelconque de `map`, `unmap` et `release` produit des liaisons dont l’application donne exactement l’état attendu. Les autres cas servent de diagnostic quand C-08 échoue.

## Règles de décision

La décision tient en deux choix indépendants : le chemin mémoire (plan A, repli (a) sparse, repli (a) non sparse, ou blocage) et l’adressage (contigu ou repli (b) segmenté). Les drapeaux ne changent jamais le plan : ils imposent des garde-fous à l’Étape 2.

### Portes

Une porte est vraie seulement si chaque cas qui la compose est `PASS` et stable sur 3 exécutions.

| Porte | Vraie si |
| --- | --- |
| `EXT` | P-01 : `VK_EXT_external_memory_host` présente, `minImportedHostPointerAlignment` puissance de 2 et ≤ 65 536 octets. |
| `IMP` | `EXT` vraie et P-04 `PASS`. |
| `SPR` | P-01 : `sparseBinding` et `sparseResidencyBuffer` vrais, et P-07 `PASS`. |
| `SPI` | `SPR` vraie, P-08 `PASS` et P-09 `PASS`. |
| `LOW4G` | P-02 `PASS` (plage contiguë d’au moins 512 Mio sous 4 Gio). |

### Tailles

- `S_gpu` = la valeur de P-06 si `SPR` est vraie ; sinon `min(maxBufferSize, maxMemoryAllocationSize)` (fenêtre non sparse d’un seul tenant).
- `S_cpu` = la valeur de P-02.
- `S_eff = min(S_gpu, S_cpu)`, arrondie au multiple de 64 Kio inférieur.
- `S_req` = la taille de fenêtre demandée. Tant que l’empreinte graphique du jeu n’est pas mesurée, `S_req = 4 Gio` (valeur provisoire, réglable par `--required-window`). Dès qu’une trace de l’exécutable donne la somme des `XMemAllocatePhysicalPages` (`F`), `S_req = max(4 Gio, 1,25 × F)` arrondi au Gio supérieur, et toutes les décisions publiées sont recalculées à partir des rapports existants, sans relancer les sondes.

### Algorithme (ordre d’évaluation)

1. Si le rapport contient un `SETUP_ERROR` : **rapport invalide**. Aucune décision ; corriger le banc.
2. Si `LOW4G` est fausse : **BLOQUÉ**. Les descriptor heaps et le code des shaders ne peuvent pas être placés sous 4 Gio, alors que 25 865 shaders tronquent le mot haut des pointeurs de tables de descripteurs. Les étapes suivantes ne sont pas évaluées.
3. Chemin mémoire :
   1. `SPR` et `IMP` et `SPI` vraies → **plan A** (zéro copie : sections importées, liées par sparse dans la CVW).
   2. `SPR` vraie, mais `IMP` ou `SPI` fausse → **repli (a) sparse** (fenêtre sparse device-local ; les pages du jeu y sont copiées et suivies par protection en écriture).
   3. `SPR` fausse → **repli (a) non sparse** (un seul buffer device-local de taille `S_gpu`, sous-alloué ; même copie que ci-dessus).
4. Adressage : si `S_eff < S_req` → **repli (b) segmenté** en plus du chemin mémoire retenu. Si en plus `S_eff < 2 Gio`, le segment est réduit à `S_eff` et le pas à `S_eff / 2` (C-11 rejoué avec ces valeurs).
5. Drapeaux (ajoutés à la décision, sans changer le plan) :

*Diagram: Quatre portes choisissent le chemin ; la taille de fenêtre ajoute le repli (b) (arbre de décision · 4 portes, 5 issues, puis l'adressage)*

Les portes s’évaluent de gauche à droite ; la première fausse fixe l’issue. Le test de taille s’applique ensuite aux trois chemins retenus.

| Drapeau | Condition | Garde-fou imposé à l’Étape 2 |
| --- | --- | --- |
| `TRUNC32` | P-05 : `trunc32` vrai, ou import de 4 Gio + 64 Kio non testé sur un pilote NVIDIA Windows. | Chaque import limité à 4 Gio − 64 Kio ; une section plus grande est découpée en plusieurs imports. |
| `POISON` | P-11 : `poison` vrai. | Jamais d’import non validé : `vkGetMemoryHostPointerPropertiesEXT` doit rendre des `memoryTypeBits` non nuls, et seules les sections créées par `xmem` (le cas validé par P-04) sont importées. Un refus d’import est traité comme fatal pour le device : bascule au repli (a) au redémarrage. |
| `IMG4G` | P-12 : `img4g` vrai, ou P-12 non testé sur un pilote NVIDIA Windows. | Pools d’images de moins de 4 Gio. |
| `ALLOC_BUDGET` | P-13 : `max_live_allocations` < 2048. | Regrouper les sections XMem en pools avant toute autre tâche de l’Étape 2 ; budget passé à `ConsoleVaWindow`. |
| `BIND_SLOW` | P-10 : p95 d’un lot de 64 liaisons > 2 ms. | Liaisons regroupées par soumission, jamais une par appel `XMemMapPhysicalPages`. |
| `COMMIT_FIRST` | P-04b : `import_uncommitted` vaut `refused` ou `crash`. | Engager toute la vue `scratch` avant l’import (le cas par défaut prévu, confirmé). |
| `WINE_OVERCOMMIT` | Wine détecté et `S_cpu` < `S_req` avec `vm.overcommit_memory` différent de 1. | Documenter le réglage `vm.overcommit_memory=1` dans le guide Wine, puis relancer P-02. |

### Validité d’une décision

- Une décision vaut pour un triplet GPU · version de pilote · OS (ou version de Wine et pilote Linux sous-jacent). Tout changement de pilote impose une nouvelle sonde.
- Le plan A exige des rapports concordants sur au moins deux GPU de la même famille et du même fournisseur. Sinon le plan publié pour cette famille est le repli (a) sparse, même si un seul GPU passe toutes les portes.
- La fonction `decide_memory_plan` implémente cet algorithme mot pour mot ; les cas D-01 à D-10 la vérifient.

## Spécificités par fournisseur et sous Wine

Les règles ci-dessus s’appliquent à tous. Ce tableau ajoute, par plateforme, les cas obligatoires en plus et ce qu’on attend, à titre d’hypothèse : une attente n’est jamais un critère, seul le rapport décide.

| Plateforme | Cas obligatoires en plus | Attente (hypothèse) | Bascule la plus probable |
| --- | --- | --- | --- |
| NVIDIA, Windows | P-05 en grande taille (`--allow-large`), P-12, P-13. Une version 617.42 et une version plus récente, si possible. | Extension présente. Un rapport sur le pilote 576.02 décrit une taille d’import tronquée à 32 bits, sans erreur ([fil NVIDIA](https://forums.developer.nvidia.com/t/vulkan-memory-import-size-truncated-on-windows/331810)). Le bug d’alias des images au-delà de 4 Go est décrit sur 596.49 et 617.42. Plafond WDDM de 4096 allocations simultanées ([forum NVIDIA](https://forums.developer.nvidia.com/t/is-there-a-maximum-number-of-graphics-driver-allocations-of-gpu-memory-in-cuda-there-is-a-limit-in-vulkan-opengl/276803)). `SPI` et `maxBufferSize` inconnus. | Plan A ou repli (a) sparse selon `SPI` ; (b) si `maxBufferSize` < 4 Gio. Drapeaux `TRUNC32` et `IMG4G` attendus. |
| AMD, Windows | P-06 obligatoire même si P-01 annonce `maxBufferSize`, car c’est la taille réellement utilisable qui compte. Au moins RDNA2 et RDNA3. | Le commentaire de `runtime/src/arena_size.h` rapporte 2 Gio pour `maxBufferSize` et `maxMemoryAllocationSize` sur une RX 6800 (pilote 26.11.2). Donc `S_eff` ≤ 2 Gio < `S_req` provisoire. `SPI` inconnu. | **Repli (b) quasi certain**, combiné au plan A ou au repli (a). |
| Intel, Windows | P-07 et P-06 sur un GPU Arc (Alchemist ou plus récent) ; un iGPU Xe si disponible. | Prise en charge de `sparseResidencyBuffer` et de l’extension non vérifiée pour ce pilote. | Repli (a) non sparse si `SPR` est fausse ; (b) selon `maxBufferSize`. |
| Wine ou Proton, pilote NVIDIA Linux | P-11 obligatoire, **avant** tous les autres cas d’import dans la série. P-02 avec `vm.overcommit_memory` à 0, puis à 1. Wine 9 ou plus récent. | Sur le pilote 610.57.04, un import refusé (fichier mappé en partage, ou memfd en lecture seule) fait échouer toutes les allocations suivantes du même `VkInstance` ([rapport NVIDIA](https://forums.developer.nvidia.com/t/vulkan-one-refused-vk-ext-external-memory-host-import-makes-every-later-vkallocatememory-on-the-vkinstance-fail-610-57-04/385900)). Les sections Wine reposent sur des mappings partagés (déduction, à vérifier par P-04). | Plan A possible si P-04 passe ; drapeau `POISON` attendu ; repli (a) si P-04 échoue. |
| Wine ou Proton, RADV ou ANV (Mesa) | Mêmes cas que la ligne précédente. | Wine gère `MEM_REPLACE_PLACEHOLDER` dans `map_view` depuis 2023 ([commit Wine](https://list.winehq.org/archives/list/wine-commits@list.winehq.org/thread/FSFZLZH5ZZOGOPSCZHMIJQVKLIJTCKIT)), mais le [bug 59603](https://list.winehq.org/hyperkitty/list/wine-bugs@list.winehq.org/message/MX65LWSV5JCP4GLPEGUPUEPJI7XVPUH2) compte ces placeholders comme mémoire engagée : une grande réservation échoue sans surréservation. | `S_cpu` réduit par défaut, donc (b) ou `WINE_OVERCOMMIT`. Chemin mémoire selon les portes. |
| llvmpipe (CI Linux) | Tous les cas que le pilote permet. | Sert à valider le banc lui-même. | Aucune décision publiée pour llvmpipe. |

### Particularités de procédure

- **Wine** : le parent détecte Wine par l’export `wine_get_version` de `ntdll`. Le script `run_memprobe_wine.sh` (nouveau, sous `runtime/test/memprobe/`) lit `/proc/sys/vm/overcommit_memory` et le transmet par `RECITY_PROBE_OVERCOMMIT`. Le rapport note les versions de Wine, du noyau et du pilote Linux.
- **NVIDIA Windows** : le cas P-12 alloue 4,5 Gio de VRAM. Sur une carte de 8 Gio ou moins, il rend `SKIPPED_RESOURCE`, et le drapeau `IMG4G` est posé par précaution (règle de la section précédente).
- **AMD Windows** : si P-06 donne `S_gpu` < 1 Gio, le rapport est marqué pour revue manuelle avant publication, car le repli (b) avec des segments aussi petits n’a pas été évalué.

## Tests de la fonction de décision

`decide_memory_plan(rapport, S_req)` est une fonction pure, sans GPU ni Windows, testée sur des rapports synthétiques écrits à la main en JSON sous `runtime/test/memprobe/fixtures/`. Chaque cas fixe la décision attendue exacte. Sauf mention contraire, `S_req` vaut 4 Gio, chaque cas est `PASS` et stable, et `LOW4G` est vraie.

| Cas | Rapport synthétique | Décision attendue |
| --- | --- | --- |
| D-01 | Toutes les portes vraies, `S_gpu` = 64 Gio, `S_cpu` = 64 Gio. | Plan A, adressage contigu, aucun drapeau. |
| D-02 | Comme D-01, mais P-09 `FAIL`. | Repli (a) sparse, contigu. |
| D-03 | `sparseResidencyBuffer` faux ; `maxBufferSize` = `maxMemoryAllocationSize` = 2 Gio. | Repli (a) non sparse et repli (b), segment de 2 Gio au pas de 1 Gio. |
| D-04 | Profil AMD Windows : toutes les portes vraies, `S_gpu` = 2 Gio. | Plan A et repli (b). |
| D-05 | P-02 : `low4g_bytes` = 256 Mio. | BLOQUÉ ; aucune autre porte évaluée. |
| D-06 | Comme D-01, mais P-09 donne `PASS`, `FAIL`, `PASS` sur 3 exécutions. | P-09 `UNSTABLE`, donc `SPI` fausse : repli (a) sparse. |
| D-07 | Wine, `vm.overcommit_memory` = 0, `S_cpu` = 1 Gio, portes vraies. | Plan A, repli (b) avec segment de 1 Gio au pas de 512 Mio, drapeau `WINE_OVERCOMMIT`, rapport marqué pour revue (S\_eff < 2 Gio). |
| D-08 | Comme D-01, plus P-11 `poison` vrai et P-05 `trunc32` vrai. | Plan A, drapeaux `POISON` et `TRUNC32` ; le plan reste A. |
| D-09 | Comme D-01, mais P-09 `CRASH` (délai dépassé). | Repli (a) sparse. |
| D-10 | Un cas en `SETUP_ERROR`. | Rapport invalide, aucune décision. |

Trois propriétés complètent ces vecteurs, vérifiées sur 10 000 rapports aléatoires (graine fixe) :

- **Monotonie** : passer un cas de `PASS` à `FAIL` ne fait jamais passer d’un repli au plan A.
- **Indépendance** : les drapeaux ne changent jamais le chemin mémoire ni l’adressage.
- **Recalcul** : avec le même rapport, augmenter `S_req` ne peut qu’ajouter le repli (b), jamais l’enlever.

## Plateformes, livrables et critères de sortie

L’Étape 1 est terminée quand chaque plateforme de la matrice a un rapport publié et une décision, et que les tests CPU passent en CI.

### Matrice minimale

| Plateforme | Minimum exigé | Exécution |
| --- | --- | --- |
| NVIDIA Windows | 2 GPU d’une même famille (par exemple Ampere ou Ada) et 1 Blackwell ; pilote 617.42 et le plus récent | Manuelle, contributeurs ([issue #2](https://github.com/pixl27/ProjectReCity/issues/2)) |
| AMD Windows | 2 GPU RDNA2, 1 RDNA3 | Manuelle |
| Intel Windows | 1 Arc ; 1 iGPU Xe si disponible | Manuelle |
| Wine ou Proton | 1 NVIDIA (pilote 610.x ou plus récent), 1 RADV | Manuelle |
| llvmpipe | — | CI Linux, job ajouté dans un nouveau fichier de workflow (aucun workflow existant modifié) |
| CPU seul | C-01 à C-14, D-01 à D-10 | CI Linux et Windows, même nouveau workflow |

### Livrables

- [ ] `runtime/test/memprobe/` : sources de `vk_memory_probe`, de `ConsoleVaWindow`, de `decide_memory_plan`, shaders GLSL, fixtures JSON et `CMakeLists.txt` autonome.
- [ ] `runtime/test/memprobe/run_memprobe_wine.sh`.
- [ ] `.github/workflows/memprobe.yml` : construction autonome, tests CPU, sonde sur llvmpipe, contrôle de non-modification (`git diff` vide sur les chemins de production).
- [ ] Un rapport `gpu-test-results/<GPU>-memprobe.json` par plateforme de la matrice.
- [ ] `docs/memprobe.md` : la table GPU · pilote · OS → décision, générée depuis les rapports.

### Critères de sortie

1. Les tests C-01 à C-14 et D-01 à D-10 passent en CI, sur Linux et sur Windows.
2. Chaque plateforme de la matrice a un rapport sans `SETUP_ERROR`, avec au plus un cas `UNSTABLE`.
3. Chaque décision publiée est reproduite à l’identique par `decide_memory_plan` relancée sur le rapport.
4. Le contrôle de non-modification passe sur la pull request finale.
5. Aucune plateforme de la matrice n’est BLOQUÉE ; sinon, l’Étape 2 attend une revue de conception sur le placement des heaps sous 4 Gio.

### Limites connues de ce cahier

- `S_req` = 4 Gio est provisoire. Seule une trace de l’exécutable donnera l’empreinte réelle ; les décisions seront alors recalculées sans relancer les sondes.
- Les sondes testent des sections de 64 Mio à 1 Gio, pas la répartition des allocations du jeu.
- Aucun cas ne mesure la bande passante GPU sur mémoire importée : c’est une question de performance, traitée après l’Étape 2.
