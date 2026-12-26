# jk-bms-tray

L'état d'une batterie gérée par un **JK BMS**, toujours visible dans la barre des tâches
d'un Raspberry Pi (Raspberry Pi OS desktop : labwc + wf-panel-pi).

- **Dans la barre** : une pastille avec une jauge et le pourcentage. Sa couleur
  indique l'état : vert au repos, bleu en charge, orange en décharge, rouge
  sous 20 %, gris si le BMS n'est pas joignable.
- **Au survol** : tension, courant, puissance, capacité restante, autonomie ou
  temps avant charge complète, écart entre cellules, températures, équilibrage,
  cycles, alarmes.
- **Clic gauche** : ouvre le dashboard web.
- **Clic droit** : menu avec les mêmes infos.

Les données viennent de [jk-bms-monitor](https://github.com/TeckOfficial/jk-bms-monitor)
(lecture du BMS en Bluetooth LE et dashboard web). Ce repo l'installe, l'ajoute
comme service systemd et y ajoute l'icône de la barre.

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
3. installe l'icône (`~/.local/bin/jkbms-tray`) et la lance avec la session
   (`~/.config/autostart/jkbms-tray.desktop`).

Le script peut être relancé autant de fois que nécessaire. Pour tout retirer :
`./uninstall.sh`. Le dossier `~/jk-bms-monitor` est conservé.

Options de l'icône (à ajouter à la ligne `Exec=` du fichier autostart) :
`--url http://autre-machine:8000`, `--interval 5`, `--low-soc 20`.

> L'icône suit la taille des icônes du panneau. Si elle est trop petite :
> clic droit sur le panneau → *Préférences du panneau* → taille des icônes, ou
> `icon_size=` dans `~/.config/wf-panel-pi/wf-panel-pi.ini`.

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
~/.local/bin/jkbms-tray                     # lancer l'icône à la main pour voir les erreurs
```

## Licence

MIT
