# jk-bms-tray

L'état d'une batterie gérée par un **JK BMS**, toujours sous les yeux sur un
Raspberry Pi : en surimpression sur la carte d'**OpenCPN**, et en option dans
la barre des tâches.

Les données viennent de [jk-bms-monitor](https://github.com/TeckOfficial/jk-bms-monitor)
(lecture du BMS en Bluetooth LE et dashboard web). Ce repo l'installe comme
service systemd et ajoute les affichages.

## Plugin OpenCPN

Un encart dans un coin de la carte :

- **Replié** : jauge, pourcentage, état (en charge, en décharge, au repos,
  batterie faible, BMS non connecté), tension et courant. La couleur suit
  l'état : bleu en charge, orange en décharge, vert au repos, rouge sous le
  seuil bas, gris sans données.
- **Clic sur l'encart** : il se déplie et ajoute la puissance, la capacité
  restante, l'autonomie ou le temps avant charge complète, la plage de tension
  des cellules et leur écart, les températures, l'équilibrage, l'état des MOS,
  cycles et SOH, l'alarme BMS, l'âge de la lecture, et une barre par cellule.
  Un deuxième clic le replie. Cliquer sur l'encart ne déplace pas la carte.
- **Bouton dans la barre d'outils** : affiche ou masque l'encart. L'icône suit
  la batterie : niveau de remplissage par pas de 10 %, même couleur que l'encart,
  éclair en charge. Elle reste donc utile même quand l'encart est masqué.
- **Mode crépuscule / nuit** : l'encart s'assombrit avec le reste d'OpenCPN.
- **Préférences** (Options → Extensions → JK BMS → Préférences) : adresse du
  monitor (par défaut `http://localhost:8000`, ou un autre appareil du réseau),
  coin de l'écran, taille, seuil « batterie faible ».

Testé en mode OpenGL avec OpenCPN 5.10.2 (Debian trixie / Raspberry Pi OS,
arm64). Le mode classique (sans OpenGL) est géré mais n'a pas été testé. Le plugin est compilé sur le Pi
contre le wxWidgets du système (API plugin 1.18). Les versions suivantes
d'OpenCPN acceptent normalement les plugins écrits pour les API plus anciennes.

Le plugin interroge le monitor toutes les 5 s dans un thread à part, donc
OpenCPN ne se bloque jamais si le monitor ne répond pas.

## Installation

Sur le Pi, avec l'utilisateur du bureau (pas en root) :

```bash
git clone https://github.com/ledouxm/jk-bms-tray.git
cd jk-bms-tray
./install.sh                         # trouve le BMS en scannant
# ou
./install.sh --address A4:C1:38:XX:XX:XX
```

Ferme l'appli JK sur ton téléphone avant : le BMS n'accepte qu'une connexion
Bluetooth à la fois.

Ce que fait le script :

1. compile et active le `bluetoothd` patché (voir plus bas), ce qui prend 5 à 20 min sur un Pi ;
2. clone jk-bms-monitor dans `~/jk-bms-monitor`, écrit l'adresse dans `config.json`
   et l'installe comme service `jk-bms-monitor` ;
3. compile le plugin OpenCPN et l'installe dans `~/.local/lib/opencpn/`. Si
   OpenCPN est fermé, le script active aussi le plugin dans `~/.opencpn/opencpn.conf`.
   S'il est ouvert, il faut le relancer puis activer « JK BMS » dans
   Options → Extensions ;
4. avec `--with-tray`, installe aussi l'icône de la barre des tâches.

Autres options : `--no-bluez-patch`, `--no-opencpn`.

Le script peut être relancé autant de fois que nécessaire. Pour tout retirer :
`./uninstall.sh`. Le dossier `~/jk-bms-monitor` est conservé.

Pour recompiler uniquement le plugin : `make -C opencpn install`.

## Icône de la barre des tâches (optionnelle)

`./install.sh --with-tray` : une pastille avec le pourcentage dans le panneau
wf-panel-pi, avec une infobulle détaillée au survol, un menu au clic droit et
l'ouverture du dashboard web au clic gauche. Elle suit la taille des icônes du
panneau (`icon_size=` dans `~/.config/wf-panel-pi/wf-panel-pi.ini`), donc
elle est petite avec le réglage par défaut.

## Le patch BlueZ : pourquoi et comment

**Symptôme** : jk-bms-monitor se connecte, puis
`BMS error: Characteristic 0000ffe1-0000-1000-8000-00805f9b34fb was not found!`,
et toutes les valeurs restent à 0.

**Cause** : certains BMS (constaté sur un JK-B1A8S10P, hw 21H, fw 21.00)
envoient deux requêtes ATT *Exchange MTU* coup sur coup juste après la
connexion. BlueZ considère la seconde comme une violation du protocole et
ferme le canal ATT. La découverte des services échoue
(`device_svc_resolved() err -5`) et le client ne voit aucun service.
`btmon` et les logs debug de `bluetoothd` montrent :

```
src/shared/att.c:can_read_data() Received request while another is pending: 0x02
src/device.c:device_svc_resolved() /org/bluez/hci0/dev_A4_C1_... err -5
```

**Correctif** : [une condition modifiée](bluez/0001-shared-att-ignore-duplicate-request.patch)
dans `src/shared/att.c`. La requête en double est ignorée au lieu de couper la liaison.

**Comment c'est installé** ([`bluez/bluez-patch.sh`](bluez/bluez-patch.sh)) :

- le paquet `bluez` de la distribution **n'est pas modifié** ;
- le script récupère les sources de **la version exacte installée**, avec les
  patchs Raspberry Pi/Debian, ajoute le correctif, compile et installe seulement
  le démon dans `/usr/local/libexec/bluetooth/bluetoothd` ;
- un drop-in systemd (`/etc/systemd/system/bluetooth.service.d/jkbms-bluez-patch.conf`)
  fait pointer `bluetooth.service` vers ce démon ;
- **mises à jour apt** : un hook apt détecte quand `bluez` change de version. Il
  remet immédiatement le démon d'origine, pour qu'un correctif de sécurité ne
  soit jamais masqué par un vieux binaire, puis relance la compilation en
  arrière-plan pour la nouvelle version. Pendant ce temps (quelques minutes),
  le BMS n'est pas lu.

```bash
sudo jkbms-bluez-patch status         # version de bluez, build, démon en cours
sudo jkbms-bluez-patch rebuild        # recompiler à la main
sudo jkbms-bluez-patch uninstall      # retour au bluetoothd d'origine
```

Si ton BMS n'a pas ce problème, installe sans le patch : `./install.sh --no-bluez-patch`.

Pour éviter complètement le patch, deux options : relier le BMS en RS485
(adaptateur USB-RS485), ou utiliser un ESP32 avec
[esphome-jk-bms](https://github.com/syssi/esphome-jk-bms) comme passerelle. Dans
les deux cas, il faut une autre source de données que jk-bms-monitor.

## Dépannage

```bash
journalctl -u jk-bms-monitor -f             # le lecteur BMS
curl -s localhost:8000/api/status           # ce que lit l'icône
grep -a jkbms ~/.opencpn/opencpn.log        # chargement du plugin par OpenCPN
~/.local/bin/jkbms-tray                     # lancer l'icône à la main pour voir les erreurs
```

## Licence

MIT, sauf le dossier `opencpn/` qui est sous GPL-2.0-or-later. Le plugin est
compilé avec l'en-tête de l'API plugin d'OpenCPN, qui est sous GPL (voir
[`opencpn/LICENSE`](opencpn/LICENSE)).
