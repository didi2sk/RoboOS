# Robo Face – kto je pri dverách

Rozpoznávanie tvárí pre zvonček RoboOS. Beží ako jeden Docker kontajner na serveri (NUC), nepotrebuje Frigate, CompreFace ani GPU.

Ako to funguje:

1. Pri zazvonení RoboOS pošle MQTT správu (`door/gong`, nastavíš v `/DOORBELL.TXT` cez `ring_topic`).
2. Robo Face si z dosky stiahne 4 snímky `/api/camera.jpg` s API tokenom, s odstupom pol sekundy.
3. Na snímkach hľadá tváre (YuNet). Každú tvár prevedie na odtlačok (SFace) a porovná ho s naučenými ľuďmi.
4. Výsledok pošle cez MQTT a zobrazí na webe.

YuNet aj SFace pochádzajú z OpenCV Zoo a majú licencie MIT a Apache-2.0. Nehľadá sa najprv celá postava ako pri Frigate, takže to funguje aj vtedy, keď stojí človek tesne pred kamerou.

## Inštalácia cez Portainer

1. **Stacks → Add stack**, meno `robo-face`.
2. Zvoľ **Repository**:
   - Repository URL: `https://github.com/didi2sk/RoboOS`
   - Repository reference: `refs/heads/main`
   - Compose path: `face-server/docker-compose.yml`
3. V časti **Environment variables** pridaj aspoň:

| Premenná | Príklad | Význam |
|---|---|---|
| `CAMERA_URL` | `https://<IP-dosky>/api/camera.jpg` | snímka z dosky (http alebo https, certifikát dosky sa nekontroluje) |
| `CAMERA_TOKEN` | `tvoj token` | API token dosky (`http token`) |
| `MQTT_HOST` | `<IP-brokera>` | MQTT broker |
| `MQTT_USER`, `MQTT_PASS` | | ak broker chce prihlásenie |

4. **Deploy the stack.** Prvé zostavenie trvá pár minút, lebo sťahuje OpenCV a modely (asi 40 MB).
5. Web je na **http://IP-servera:3020**.

Bez Portaineru to spustíš takto:

```bash
cd RoboOS/face-server
CAMERA_URL=https://<IP-dosky>/api/camera.jpg CAMERA_TOKEN=<token> MQTT_HOST=<IP-brokera> docker compose up -d --build
```

Pri aktualizácii daj v Portaineri pri stacku **Pull and redeploy**.

### Ďalšie premenné

| Premenná | Predvolené | Význam |
|---|---|---|
| `TRIGGER_TOPICS` | `door/gong` | MQTT témy, ktoré spustia rozpoznanie (čiarkou oddelené) |
| `THRESHOLD` | `0.40` | od akej podobnosti (0–1) sa tvár uzná; vyššie = prísnejšie |
| `FRAMES` | `4` | koľko snímok sa pozrie pri jednom zazvonení (skončí skôr, keď si je istý) |
| `FRAME_GAP` | `0.5` | sekundy medzi snímkami |
| `DELAY` | `0` | čakanie po zazvonení pred prvou snímkou |
| `MIN_FACE` | `40` | menšie tváre (px) sa ignorujú |
| `COOLDOWN` | `5` | ďalšie zazvonenie do toľkých sekúnd sa ignoruje |
| `KEEP_EVENTS` | `200` | koľko posledných zazvonení sa uchová |
| `WEB_PASSWORD` | | heslo webu (HTTP Basic, meno ľubovoľné); prázdne = bez hesla |
| `MQTT_BASE` | `roboface` | základ MQTT tém |
| `HA_DISCOVERY` | `homeassistant` | prefix Home Assistant discovery; prázdne = vypnuté |
| `WEB_PORT_HOST` | `3020` | port webu na serveri |
| `DATA_PATH` | `/opt/robo-face` | kde sa ukladajú ľudia a zazvonenia |

## Učenie

Na webe pridaj osobu a daj jej 3–10 tvárí:

- **Add photos…:** fotky z mobilu. Z každej fotky sa vezme najväčšia tvár.
- **Take from camera:** osoba sa postaví pred zvonček a Robo Face si ju odfotí.
- **Zo zazvonení (najlepšie):** pod každou tvárou v zozname *Rings* vyber meno alebo *new person…*. Tieto tváre sú z tej istej kamery a pri tom istom svetle, takže rozpoznávanie spoľahlivo zlepšia.

Z dosky sa ukladajú len výrezy tvárí (112 × 112), odtlačky a posledné zazvonenia, a to iba na tvoj server. Zlú vzorku zmažeš krížikom.

## Živý náhľad

Hore na stránke klikni pri **Live** na **Show**. Obraz z dosky sa obnovuje zhruba dvakrát za sekundu a tváre sú orámované: zelená = známa osoba (meno a skóre), červená = neznáma, sivá = tvár je menšia ako `MIN_FACE` (podíď bližšie); pod obrazom je počet nájdených tvárí. Hodí sa na nastavenie kamery a na overenie, či ťa spozná, ešte pred prvým zazvonením. Kým je náhľad otvorený, doska posiela snímky, a keď ho zavrieš alebo prepneš kartu, prestane. Viac divákov naraz dostane ten istý snímok (`LIVE_MIN_GAP`, predvolene 0,4 s).

## Home Assistant

Cez MQTT discovery sa samo vytvorí zariadenie **Robo Face**:

- **Person at the door** (senzor): meno, `unknown` (neznáma tvár), `none` (žiadna tvár) alebo `error`. Atribúty obsahujú všetky tváre so skóre.
- **Last face** (kamera): snímka s orámovanými tvárami.
- **Recognize now** (tlačidlo).

MQTT témy:

| Téma | Obsah |
|---|---|
| `roboface/name` | meno (retained) |
| `roboface/result` | JSON: `name`, `score`, `people`, `unknown`, `faces`, `time` |
| `roboface/snapshot` | JPEG (retained) |
| `roboface/cmd` | `recognize` = rozpoznaj teraz |
| `roboface/status` | `online` / `offline` |

Príklad notifikácie s menom a fotkou:

```yaml
alias: Zvoncek - kto prisiel
triggers:
  - trigger: mqtt
    topic: roboface/result
actions:
  - action: notify.mobile_app_telefon
    data:
      title: Zvonček
      message: >
        {% set r = trigger.payload_json %}
        {% if r.people %}Pri dverách: {{ r.people | join(', ') }}
        {% elif r.name == 'unknown' %}Neznámy človek pri dverách
        {% else %}Niekto zvoní (tvár nevidno){% endif %}
      data:
        image: /api/camera_proxy/camera.robo_face_last_face
```

## HTTP API

| | |
|---|---|
| `GET /api/live.jpg` | aktuálny obraz z kamery s orámovanými tvárami |
| `GET /api/state` | ľudia, posledné zazvonenia, stav |
| `POST /api/recognize` | rozpoznaj z kamery; s telom JPEG rozpozná tú fotku; `?url=` stiahne obrázok z adresy |
| `POST /api/people` `{"name":…}` | pridaj osobu |
| `POST /api/people/<meno>/photo` | telo = fotka |
| `POST /api/people/<meno>/snap` | fotka z kamery |
| `POST /api/events/<id>/assign` `{"face":0,"name":…}` | nauč tvár zo zazvonenia |
| `DELETE /api/people/<meno>[/<vzorka>]`, `DELETE /api/events/<id>` | mazanie |

## Test

Potrebuje Python s `opencv-python-headless numpy paho-mqtt`, `mosquitto` a `openssl`:

```bash
python3 get_models.py models
python3 test.py models <priečinok s fotkami>
```

Priečinok s fotkami musí obsahovať `person_a1.jpg` a `person_a2.jpg` (rovnaký človek), `person_b.jpg` (iný človek, sám) a `other.jpg` (tretí človek). Test nasimuluje dosku cez HTTPS s tokenom a MQTT broker a overí učenie, rozpoznanie, MQTT, HA discovery, mazanie a reštart.
