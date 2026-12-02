# Profil LOD / culling — procédure de test

Le but est de savoir **quelle famille d'objets** remplit les pics de 22 000 à 24 700 draws par paire d'yeux, puis de régler seulement celle-là.

Aucun de ces dvars n'est forcé par le mod (vérifié dans `src/`). Les valeurs tapées à la console ne sont pas sauvegardées tant qu'on ne touche pas aux options du jeu. Pour remettre la valeur par défaut d'un dvar : `reset <nom>`.

## Préparation
1. Lancer la build Lab avec « CPU performance capture » activé.
2. Aller à un endroit lourd et **rester immobile**, toujours au même endroit et le regard dans la même direction. Exemple : invasion, le passage qui faisait 24 000 draws vers 106–118 s de la capture du 29/11.
3. Ouvrir la console (desktop) et noter les valeurs actuelles en tapant juste le nom de chaque dvar :
   `r_highLodDist`, `r_mediumLodDist`, `r_lowLodDist`, `r_lowestLodDist`, `r_zfar`, `r_umbra`, `r_smodelInstancedRenderer`, `r_smodelInstancedThreshold`, `sm_usedSunCascadeCount`, `sm_maxLightsWithShadows`, `sm_spotLimit`.

## Étape 1 — diagnostic : qui produit les draws ?
Ce sont des réglages **de mesure**, pas de jeu : certains font disparaître des objets.

Lancer `vr_perfStart`, puis, pour chaque ligne : taper la commande, attendre 5 secondes, taper la remise, attendre 5 secondes. Mettre `vr_perfMark visual` avant chaque bascule pour que je retrouve les segments.

| # | Bascule | Remise | Ce que ça mesure |
|---|---|---|---|
| D1 | `r_drawSModels 0` | `reset r_drawSModels` | modèles statiques (décor, props) |
| D2 | `r_spotLightShadows 0` | `reset r_spotLightShadows` | ombres des spots |
| D3 | `sm_usedSunCascadeCount 1` | `reset sm_usedSunCascadeCount` | cascades d'ombre soleil |
| D4 | `fx_draw 0` | `reset fx_draw` | effets (particules, fumée) |
| D5 | `r_umbra 0` | `reset r_umbra` | si l'occlusion Umbra aide (le nombre devrait **monter**) |

Terminer par `vr_perfStop`.

## Étape 2 — réglages jouables
Ces réglages ne s'appliquent qu'aux familles qui pèsent lourd à l'étape 1.

| Famille | Réglages à essayer |
|---|---|
| Modèles statiques | baisser `r_lowestLodDist` puis `r_lowLodDist` d'environ 30 % (au-delà, les objets lointains passent au LOD bas puis disparaissent) ; essayer `r_smodelInstancedThreshold` plus bas, pour instancier davantage |
| Ombres des spots | `sm_maxLightsWithShadows` et `sm_spotLimit` à 2, puis 1 |
| Cascades soleil | `sm_usedSunCascadeCount` en dessous de la valeur actuelle (le statut indique 2 actives sur 3) |
| Distance de vue | `r_zfar` (0 = désactivé) : une valeur finie coupe tout ce qui est au-delà, dans le brouillard |

Refaire une capture avec le réglage retenu, au même endroit, puis :
```
python -I tools/analyze_region_capture.py <capture.bin> --output <dossier>
python -I tools/compare_region_captures.py <dossier_avant> <dossier_apres>
```

Une fois les valeurs validées, je les intègre en profil VR dans le launcher.
