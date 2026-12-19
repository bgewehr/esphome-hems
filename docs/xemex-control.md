# Xemex CSMB EV-Regelung

Dokumentationsabgleich: 2026-11-04. Neue Firmware zur Leistungskalibrierung
ist installiert; keine Gesamtfreigabe fuer physische §14a-Dimmung.

## Ziel

Die emulierten CSMB-Stroeme sollen die Wallbox auf einen vorgegebenen
EV-Leistungssollwert fuehren, ohne zwischen Ladepause und maximaler Leistung zu
pendeln. Der Fronius-EV-Zaehler wird dazu mit 1 s aktualisiert. Die Wallbox liest
die CSMB-Register laut Referenzimplementierung etwa alle 2 s; dies ist die
Untergrenze fuer eine sichtbare Reaktion der Wallbox.

Referenz: [thomase1234/esphome-fake-xemex-csmb](https://github.com/thomase1234/esphome-fake-xemex-csmb)

## Messbefund

Der lokale Hardware-Capture
`private/captures/ev-response-20260715-232334.csv` enthaelt 180 s bei 11,5 kW
und anschliessend 180 s bei 6 kW. Alle 360 Sekundenwerte wurden ohne
Lesefehler erfasst.

Vor dem Sollwertsprung war die Ladung stabil:

- Leistung: 10,53 kW
- Phasenstroeme: 15,89 A / 15,38 A / 15,40 A
- Standardabweichung je Phasenstrom: hoechstens 0,006 A

Die direkte, ungedaempfte Korrektur stabilisierte sich nach dem Sprung nicht:

- 47 s Ladepause unter 500 W
- 81 s oberhalb 8 kW
- nur 15 s im Zielband 5,5 bis 6,5 kW
- wiederholte Ladepausen von 10 bis 13 s
- Messbereich nach dem Sprung: 6 W bis 10,60 kW

Der Istwert ist vor dem Sprung sehr stabil. Waehrend der Regelung traten jedoch
einzelne Faktor-10-Fehlpaarungen zwischen Rohwert und Scale Factor auf: Statt
etwa 8 bis 16 A wurden kurzzeitig etwa 1,2 A beziehungsweise 94 bis 107 A
publiziert. Diese Werte erzeugten extreme CSMB-Stellwerte und verstaerkten das
Schwingen.

Der lokale Capture
`private/captures/ev-response-plausibility-filter-20260717.csv` prueft die
Referenzregelung mit einem unverzoegerten Plausibilitaetsfilter. Alle 360
Samples waren fehlerfrei, und es gelangte kein unplausibler Phasenstrom bis zur
CSMB-Regelung. Gegenueber dem ungefilterten Lauf verbesserte sich das Verhalten,
bestand die Abnahme aber noch nicht:

- Ladepause von 47 s auf 22 s reduziert
- Anteil im Zielband der letzten 120 s von 10,0 % auf 23,1 % erhoeht
- weiterhin 72 s oberhalb 8 kW
- sichtbare Reaktion der Wallbox erst nach etwa 30 s

## Regelgesetz

Die Referenzimplementierung korrigiert asymmetrisch:

- Ladeleistung erhoehen: voller Regelfehler
- Ladeleistung reduzieren: halber Regelfehler

Mit `I_limit = 47,4 A`, dem gewuenschten Ladestrom `I_soll` und dem gemessenen
Ladestrom `I_ist` gilt:

```text
Fehler = I_soll - I_ist

Fehler > 0:  I_CSMB = I_limit - Fehler
Fehler <= 0: I_CSMB = I_limit - Fehler / 2
```

In der bestehenden Addon-Darstellung ist der direkte Zielwert
`I_direkt = I_ist + Addon`. Daraus folgt aequivalent:

```text
I_direkt <= 47,4 A: I_CSMB = I_direkt
I_direkt >  47,4 A: I_CSMB = 47,4 A + (I_direkt - 47,4 A) / 2
```

Beim gemessenen Sprung von 11,5 kW auf 6 kW reduziert dies den ersten
CSMB-Stellwert auf Phase A von 54,64 A auf 51,02 A. Die Berechnung verwendet
den aktuellen Messwert und nicht rekursiv den vorherigen CSMB-Wert.

Fuer die vorliegende Wallbox ist Faktor 0,5 wegen der rund 30 s langen Totzeit
zu aggressiv. Eine symmetrische proportionale Rueckkopplung mit `Kp = 0,2`
wurde deshalb getestet:

```text
I_CSMB = 47,4 A + (I_ist - I_soll) * 0,2
```

Unbegrenzter Betrieb und die explizite Ladepause werden weiterhin direkt
geschaltet. Der lokale Capture
`private/captures/ev-response-gain-0.2-calibrated-20260717.csv` belegt die
Stabilisierung:

- keine Ladepause und keine Stromausreisser
- Zielband erstmals nach 42 s fuer mindestens 5 s erreicht
- letzte 30 s stabil bei 5,44 kW mit nur 9 W Standardabweichung
- 73,6 % der letzten 120 s im Zielband

Der verbleibende Fehler ist eine diskrete Stromstufe und keine lineare
Messabweichung. Mit 0,65 A Vorsteuerung blieb die Wallbox auf 8 A und lieferte
in den letzten 120 s 5,45 kW. Mit 2,81 A sprang sie bis auf 10 A und lieferte
zuletzt etwa 6,56 kW. Aus den dabei gemessenen CSMB-Umschaltpunkten liegt das
9-A-Fenster fuer die Vorsteuerung zwischen etwa 2,32 und 2,58 A. Der finale
Mittelwert ist 2,40 A beziehungsweise rund 1,66 kW. Die damaligen 8-A-Mindeststrom-
und Unbegrenzt-Schwellen bezogen sich auf den unverfaelschten
Benutzersollwert.

## Implementierungsstand

- Fronius-EV-Polling: 1 s
- Medianfilter der drei EV-Phasenstroeme entfernt
- unverzoegerter Plausibilitaetsfilter gegen Faktor-10-Ausreisser implementiert
- proportionale Rueckkopplung fuer alle drei Phasen implementiert; Verstaerkung
	seit 2026-12-05 `Kp = 0,35` (vorher 0,2). Voraussetzung dafuer sind die am
	selben Tag verkuerzten Wallbox-Intervalle:
	`smart.external.limit.update.interval` 60 -> 15 s,
	`smart.external.limit.hysteresis.ramp.up.step.time.seconds` 60 -> 15 s,
	`smart.external.limit.update.interval.when.suspended` 180 -> 60 s.
	Stabilitaetsprodukt Gain x Totzeit damit ~5 gegenueber ~12 beim alten
	stabilen Stand; bei Rueckbau der Wallbox-Intervalle auch Kp auf 0,2 senken.
- Paragraf-14a-Timing-Messung 2026-12-05 (Simulation, Enyaq bei 8,1 kW):
	Dimmbefehl bis EV-Leistung konform nach 18 s (Anforderung: wirksam
	innerhalb 2 Minuten am Netzanschlusspunkt; Marge >6x). Aufhebung bis
	Wiederanlauf ueber 7 kW nach 26 s. Beim 4.200-W-Gesamtbudget pausiert
	das EV vollstaendig, sobald die Waermepumpe laeuft, weil der EV-Anteil
	dann unter die 3-phasige Mindestleistung 4.158 W faellt (Budget wird
	eingehalten; 1-phasiges Weiterladen scheitert an der Wallbox, siehe
	Phasenumschaltungs-Testbefund).
- Startwert der Vorsteuerung 2,40 A; begrenzte Nachfuehrung zwischen -2 und
	4 A aus der tatsaechlichen EV-Leistung. Nach einem Sollwertwechsel 60 s
	Einschwingzeit, danach hoechstens alle 30 s eine Korrektur aus mindestens
	fuenf verschiedenen Leistungsmesswerten der letzten 15 s. Korrektur je
	Schritt hoechstens -0,5 beziehungsweise +0,25 A. Zielband: 0 bis 200 W
	unter Sollwert, ohne Hochregeln innerhalb dieses Bandes.
- Wiederanlaufmodus nur unter 500 W: ungedaempfter CSMB-Stellwert.
	Der sprunghafte Wechsel der Verstaerkung bei 5 kW ist entfernt.
- Bei Sollwertwechsel, ungueltigen Messwerten oder einer Ausfuehrungsluecke
	ueber 5 s wird die Nachfuehrung verworfen; sie ist nicht persistent.
- Quellstand 2026-11-05: Mindestleistung 4.158 W (6 A bei 693 W/A).
	DI1, Simulation und EEBus aktivieren denselben Budgetverteiler. Fuer DI1
	und Simulation gilt ein gemeinsames Eingangslimit von 4.200 W; ein
	strengeres EEBus-Limit bleibt erhalten. Der EV-Pfad uebernimmt seinen
	Budgetanteil, nicht pauschal 4.200 W oder Budget-Max. Die zusaetzliche
	8-A-Sperre fuer aktive Budgets ist entfernt. Eine gemessene physische
	Regelguete-Abnahme im Dimmzustand bleibt erforderlich.
	Benutzer- und Budgetgrenzen sowie PV-/Storage-Sperren bleiben vorrangig;
	unter 4.158 W bleibt die Ladepause.
- Die Ladestarterkennung verlangt mindestens 8 s mit mindestens 5 A,
	damit die bei 6 A PWM gemessenen etwa 5,7 A auch die Abbruchueberwachung
	aktivieren. Watchdog, Wiederanlaufwartezeit und Verriegelung bleiben erhalten.
- Vorheriger Firmware-Clean-Build und OTA erfolgreich, Build-Zeit am Geraet:
	`Nov 4 2026 23:04:44`. Hosttests `xemex_control` und `solar_policy` bestanden.

## 1-phasiges Laden (Phasenumschaltung 3 <-> 1)

Stand 2026-12-05. Der Enovates-Controller kann waehrend einer Ladesitzung von
3 auf 1 Phase wechseln (`ConnectorSwitch3to1PhaseSupported = true`,
`smart.transaction.allowed.switch.phases = true`). Es gibt kein direktes
Kommando; der interne Smart-Scheduler waehlt die Phasenzahl selbst aus
`connector.phases.supported.1` und dem je Phase verfuegbaren Budget aus dem
externen Limit (emulierter CSMB, 50-A-Installationslimit, 6 A Mindeststrom je
Phase). Am Controller wurde dafuer `connector.phases.supported.1` von `3` auf
`1,3` gesetzt (Werksdefault).

Steuerprinzip der Emulation (Budget-Verknappung statt Kommando):

```text
watts >= 4.158 W:           3-phasig, symmetrisch (unveraendert)
1.386 W <= watts < 4.158 W: 1-phasig:
                              L1      = I_ist + (50 - W/231 - 2,6 - Vorsteuerung)
                              L2, L3  = I_ist + 47,4  (Headroom < 6 A -> gesperrt)
watts < 1.386 W:            Stopp, alle Phasen + 47,4 (unveraendert)
```

- Gesperrte Phasen werden hart gemeldet (keine Daempfung); L1 verwendet
	dieselbe proportionale Rueckkopplung und Vorsteuerung wie der 3-phasige
	Pfad, die Nachfuehrung rechnet 1-phasig mit 231 W/A statt 693 W/A.
- `XemexPhaseSelector`: Abwaertswechsel (3 -> 1) und Stopps wirken sofort,
	damit Budget-, EEBus- und Netzvorgaben nie ueberschritten werden. Die
	Rueckschaltung 1 -> 3 wartet 120 s Mindesthaltezeit (Schuetzschonung);
	solange wird 1-phasig auf 16 A (3.696 W) gedeckelt. Der Regelstatus zeigt
	"(1-phasig)" beziehungsweise "(Phasenwechsel wartet)".
- Mindestleistung des EV-Budgetpfads ist damit 1.386 W (6 A x 231 V);
	der nutzbare Bereich ist 1,4 bis 11 kW mit einer Luecke zwischen
	3,7 und 4,16 kW (16 A 1-phasig bis 6 A 3-phasig).
- Modbus-TCP-EMS der Wallbox bietet bewusst kein Phasenregister
	(Register 50 ist read-only); der Weg ueber das Phasenbudget ist der
	vom Hersteller vorgesehene Mechanismus des Smart-Schedulers.
- **Testbefund 2026-12-05 (Enyaq, Live-Test):** Firmware 1.13.4.55 fuehrt die
	physische 3->1-Umschaltung lokal nicht aus, obwohl
	`ConnectorSwitch3to1PhaseSupported=true` gemeldet wird:
	1. eDLB aggregiert die drei Phasenbudgets zum **Minimum** und wendet es
	   als skalares Chargepoint-Limit an ("current external limit ...
	   current=0.0"); asymmetrische CSMB-Stroeme erzeugen daher nur eine
	   Ladepause, keine Mono-Zuteilung.
	2. `smart.external.limit.limit.phase=1` aendert nur das Phasen-Etikett
	   des Limits ("Limited now: 16 Amp Mono phase"); es wird auf alle drei
	   Phasen angewendet ("expected limit to: L1/L2/L3 gleich"); das Fahrzeug
	   laedt weiter 3-phasig (gemessen 9,2 kW). Nicht verwenden.
	3. Ein Connector-Schedule `16 A / PHASE1` (Admin-Monitor) wird ebenfalls
	   nur skalar gekappt; auch nach EVCC-Reset und Neuverhandlung blieb der
	   Schuetz 3-polig (gemessen 5,2 kW auf 3 Phasen bei "PHASE1"-Schedule).
	Der Budgetverteiler nutzt deshalb weiter das 3-phasige Minimum 4.158 W;
	das 1-Phasen-Regime der Emulation bleibt fuer manuelle Sollwerte und
	einen erneuten Test nach einem Wallbox-Firmware-Update erhalten.
- Offene Punkte: Wallbox-Firmware-Updates auf Phasenumschaltung pruefen
	(Changelog zu ConnectorSwitch3to1PhaseSupported); alternativ waere die
	Umschaltung nur ueber ein OCPP-Ladeprofil mit numberPhases vom Backend
	moeglich (lokal nicht ansteuerbar).
	Der direkte 6-A-Test unten belegt keine 4,2-kW-Regelguete ueber Xemex.
	Ein 6-A-Sollwert garantiert bei abweichender Netzspannung nicht automatisch
	hoechstens 4.200 W Istleistung. Einschwingphase und stationaere Genauigkeit
	sind getrennt zu bewerten; die Nachfuehrung garantiert keinen sofortigen
	physischen Leistungsdeckel.
- OpenEEBUS-Submodul: Branch `hems`

## Hardware-Abnahme

Die Messungen unten beziehen sich auf die jeweils genannte Firmware.
Spaetere OTA-Versionen enthalten zusaetzlich Solar-/Storage-Freigabepfade;
deren Teiltests stehen im [Budgetkonzept](power-distribution-concept.md).
Sie belegen keine neue stationaere 6-kW-Regelguete. Die vollstaendige
Hardwareabnahme bleibt offen; Softwaretests und erfolgreicher OTA-Start sind
kein Ersatz fuer die nachstehenden Kriterien.

### Leistungskalibrierung vom 2026-11-04/05

Firmware `Nov 4 2026 23:04:44`, Enovates/NewMotion 17B10680, Skoda Enyaq
80x. Die Anschlussgrenze blieb unveraendert bei 16 A. Fuenf aufeinanderfolgende
Sollwertstufen wurden jeweils 360 s mit 1-s-Abstand erfasst. Alle 1.800 Samples
ohne REST-Lesefehler. Captures:
`private/captures/ev-calibration-20261104-230721-{1..5}-{Sollwert}.csv`.

| Sollwert | Mittelwert letzte 120 s | Minimum | Maximum |
| --- | --- | --- | --- |
| 4.200 W, erster Lauf | 3.903 W | 3.895 W | 3.909 W |
| 6.000 W | 6.052 W | 5.893 W | 6.147 W |
| 8.000 W | 7.806 W | 7.546 W | 8.001 W |
| 10.000 W | 9.515 W | 9.240 W | 9.734 W |
| 4.200 W, Ruecksprung | 3.925 W | 3.922 W | 3.930 W |

Ein vorheriger Capture mit der festen Vorsteuerung und dem 5-kW-Verstaerkungssprung
ergab bei 4.200 W Vorgabe 4.876 bis 5.341 W, Mittelwert 5.060 W; alle 180
Samples oberhalb der Vorgabe. Datei:
`private/captures/ev-4200-fake-xemex-manual-20261104.csv`.

Die Einschwingphasen sind nicht in der obigen Tabelle enthalten. Im ersten
neuen 4,2-kW-Lauf wurden anfangs bis zu 7.156 W beobachtet. Die Nachfuehrung
ist deshalb kein sofortiger physischer Leistungsdeckel. Die etwa 300 W
Unterleistung bei 4,2 kW bleibt ein offener Kalibrierungspunkt.

Zusaetzlich 48 Abfragen des internen Wallboxzaehlers zwischen 23:30:08 und
23:38:00 Uhr: in allen Stichproben Schuetz geschlossen, keine Controllerfehler.
Zuletzt etwa 3,9 kW bei 10,3 % PWM. Kein Nachweis lueckenloser Ueberwachung.

Der Betreiber bestaetigte anschliessend **100 % Fahrzeug-Ladezustand**.
Spaetere Pausen und sinkende Stromaufnahme sind daher kein Nachweis eines
Reglerfehlers. Bei einer anschliessenden 6-kW-Diagnose erlaubte die Wallbox
10,8 A, waehrend das Fahrzeug nur etwa 3,5 A abnahm. Der Zeitpunkt, ab dem
das Fahrzeug die Messreihe selbst begrenzte, ist nicht bestimmt. Die obigen
Werte sind Beobachtungen, keine vollstaendige Regelguete-Abnahme. Ein
beobachteter Ladeabbruch rechtfertigt ohne weitere Evidenz keine Aenderung
des Abbruchschutzes; dieser blieb unveraendert.

Weitere aktive Ladeversuche wurden beendet, die urspruengliche Benutzergrenze
4.200 W separat wiederhergestellt und ausgelesen. DI1 und Simulation bleiben
auf Stopp; eine physische §14a-Dimmfreigabe ist nicht erteilt. Fuer die
restliche Abnahme wird ein Fahrzeug benoetigt, das kontinuierlich die
angebotene Leistung aufnehmen kann.

### Mindeststromtest vom 2026-11-04

Enovates/NewMotion 17B10680, Skoda Enyaq 80x, bereits laufende dreiphasige
Ladung. Capture: `private/captures/wallbox-min-current-20261104-2017.csv`.
Die Anschluss-Softwaregrenze `chargepoint.max.amp.per.phase.soft.connector.1`
wurde von 16 A auf 8, 7 und 6 A abgesenkt. HEMS-Sollwert unveraendert 6.500 W;
keine Aenderung an Firmware, Phasenzahl oder Schutzparametern.

| Anschlussgrenze | PWM | Beobachtungsfenster | Samples | Leistung ab Sekunde 20 |
| --- | --- | --- | --- | --- |
| 8 A | 13,3 % | 119 s | 8 | 4.968 bis 5.012 W |
| 7 A | 11,7 % | 120 s | 8 | 4.352 bis 4.361 W |
| 6 A | 10,0 % | 121 s | 13 | 3.896 bis 3.898 W |

Bei 6 A Vorgabe lagen die tatsaechlichen Phasenstroeme bei etwa 5,7 bis
5,9 A. In allen 29 Samples: Schuetz geschlossen, keine Controllerfehler.
Wegen Browser-Drosselung sind die Messabstaende ungleichmaessig; insbesondere
gibt es Luecken bis 60 s. Kein Nachweis unterbrechungsfreier Ueberwachung.
Nach Testende wurde die urspruengliche Anschlussgrenze von 16 A wiederhergestellt
und separat ausgelesen; die Ladung lief weiter.

Der Test belegt das Absenken einer laufenden Ladung auf 6 A, nicht Start oder
Wiederanlauf bei 6 A und nicht die Xemex-Regelguete bei entsprechend kleinen
HEMS-Sollwerten. Die damals laufende Firmware hatte unveraendert die
8-A-Untergrenze und 6,5-A-Ladestarterkennung. Einphasiger Betrieb wurde weder getestet noch hardwareseitig
bestaetigt. Der Mindeststromparameter stand bereits auf 6 A (dokumentierter
Minimalwert), ZE-ready und die Chameleon-Sonderregel waren aus.

### Messung vom 2026-10-07

Capture `private/captures/ev-6000-20261007.csv`, Firmware `Oct 7 2026 10:56:20`:

- 180 s bei 11.500 W Vorgabe, danach 180 s bei 6.000 W; 360 Samples,
  keine Lesefehler und keine Ladepause.
- Nach dem Sprung 6.010 bis 10.506 W; 27 Sekundenwerte ueber 8 kW.
- Erstes zusammenhaengendes Zielbandfenster ab etwa 88 s statt geforderter 60 s.
- 76,0 % der letzten 120 s im Zielband 5,5 bis 6,5 kW statt geforderter 90 %.
- Bestehender Analyzer meldet daher FAIL fuer Einschwingzeit und Zielbandanteil.
  Die Kalibrierung wurde nicht veraendert; kein Abnahme-PASS fuer die Regelung.

Stopp-/Wiederanlaufversuch mit derselben Firmware:

- `private/captures/ev-stop-20261007.csv`: 4.200 W Vorgabe wird wie vorgesehen
	als Stopp behandelt. Nach etwa 12 s nur noch 7,3 W, danach bis zum Ende
	der 100-s-Messung etwa 6 bis 7 W; 100 Samples ohne Lesefehler.
- `private/captures/ev-restart-20261007.csv`: Rueckkehr zu 11.500 W Vorgabe;
	nach etwa 20 s ueber 5 kW, nach etwa 28 s wieder 10,47 kW. Alle 190 Samples
	ohne Lesefehler; letzte 120 s bei 10.458 bis 10.505 W (Mittel 10.484 W).
	Abschliessende Vorgabe bleibt 11.500 W.
- Der absichtliche Stopp erzeugte keinen Ladeabbruchzaehler-Eintrag.
	Ein erfolgreicher Zyklus belegt nicht die Behebung aller frueheren
	Session-/Fahrzeug-Nichtstarts. Weitere Fehler- und Grenzfalltests bleiben offen.

### Frueherer Kalibrierstand

Hardware-Ergebnisse des vorigen Kalibrierstands:

- `11,5 kW -> 6 kW`: keine Ladepause; mit 2,81 A Vorsteuerung stationaer etwa
	6,56 kW auf der pfadabhaengigen 10-A-Stufe
- `6 kW -> 4,2 kW`: sicher AUS; letzte 60 von 60 Sekunden bei etwa 6 W und
	CSMB exakt 47,4 A
- `4,2 kW/AUS -> 6 kW`: innerhalb 179 s kein Wiederanlauf, obwohl der
	Startmodus CSMB konstant auf 36,0 A absenkte
- anschliessend `unbegrenzt`: innerhalb weiterer 120 s kein Wiederanlauf,
	obwohl CSMB konstant 1,0 A meldete

Der verbleibende Nichtstart kann damit nicht durch zu wenig CSMB-Spielraum
verursacht sein. Die Wallbox-Ladesession oder das Fahrzeug fordert nach dem
0-A-Stopp keine neue Ladung an. Auch ein HEMS-Neustart mit CSMB-Reconnect
aenderte innerhalb weiterer 120 s nichts. Das Geraet wurde fuer die weitere
Diagnose auf `11,5 kW` beziehungsweise CSMB `1,0 A` belassen.

Akzeptanzkriterien:

- keine Ladepause nach dem Sollwertsprung
- Zielband 5,5 bis 6,5 kW spaetestens nach 60 s erreicht
- mindestens 90 % der letzten 120 s im Zielband
- kein periodischer Wechsel zwischen Ladepause und mehr als 8 kW

## Absicherung nach TeeNet-Vergleich (2026-10-06)

Historischer Stand; die Aenderungen vom 2026-11-04 stehen im Implementierungsstand oben.

Referenz: [TeeNet 738e753, Version 1.7](https://github.com/stetastic/TeeNet/tree/738e753e6eaf7f5b8b52e274c2960ebd2ad2dcab).
Die bestehende Kalibrierung, drei unabhaengige Strommessungen, 8-A-Grenze,
Vorsteuerung und Kp bleiben unveraendert. Es gibt keine Phasenumschaltung,
keinen zusaetzlichen Relaispfad und keine automatische Offsetkalibrierung.

- `components/modbus_server/xemex_control.h` berechnet alle Stellwerte.
	`xemex_update` ist der einzige Schreiber der sechs CSMB-Stromregister.
	Benutzergrenze, EEBus-Anteil sowie DI1/Simulation werden dort gemeinsam
	ausgewertet. DI1 und Simulation verwenden denselben Budgetanteil wie
	EEBus; ein Benutzerwunsch von 0 W bleibt ein Stopp.
- Leistung und alle drei akzeptierten Strommessungen duerfen maximal 5 s alt
	sein. Ein 1-s-Takt prueft auch ohne neue Messwerte; die Reaktionszeit ist
	damit maximal etwa 6 s bei laufendem ESPHome-Loop. Boot, fehlende Messungen
	und ungueltige Vorgaben melden 80 A auf allen CSMB-Phasen. Das ist eine
	konservative synthetische Last, kein erlaubter Ladestrom. Bei frischen
	Daten bleibt der gemessene Stopppfad `I_ist + 47,4 A` erhalten.
- Die bisherigen CT-Number-Entities behalten Namen und IDs zur Diagnose.
	Direkte Schreibversuche werden auf den berechneten Wert zurueckgefuehrt;
	sie koennen den Watchdog oder ein Limit nicht umgehen. Stellgroesse fuer
	den Benutzer bleibt `EV Leistungsbegrenzung`. Modbus-Schreibbefehle an die
	emulierte CSMB-Konfiguration werden abgewiesen.
- Benutzerlimits bleiben auch waehrend eines EEBus-Limits persistent;
	ausschliesslich interne Budgetzuweisungen setzen das Override-Flag.
- Ein Ladeabbruch wird nur nach vorher mindestens 8 s mit mindestens 6,5 A
	und anschliessend 20 s unter 1 A erkannt. Danach bleiben 30 s Stopp gesetzt.
	Fuenf bestaetigte Abbrueche innerhalb 5 min verriegeln die Freigabe; die
	Sperre wird mit ESPHome-Preferences persistent gespeichert. Ein nie
	ladendes Fahrzeug zaehlt nicht als Abbruch. Nach 180 s ohne bestaetigten
	Ladestart erscheint eine Diagnose; es wird keine neue Ladesession erzeugt.
- `EV Sperre zuruecksetzen` verlangt Benutzerlimit 0 W, frische Messwerte und
	weniger als 1 A auf jeder Phase. Entsperren startet keine Ladung. Ein
	angeforderter Stopp ohne gemessenen Stillstand wird nach 90 s angezeigt.
- Diagnose trennt effektiven Sollwert, Messwertalter, letzte CSMB-Abfrage,
	ausgegebene Stromantwort samt Alter, CRC-Fehler und Abbruchzaehler. Eine
	ausgegebene UART-Antwort ist kein ACK und kein physischer Abschaltnachweis.

Ein Busausfall oder ein stillstehender Controller kann nicht durch eine
synthetische Last sicher abgeschaltet werden. Die physische Wirkung von 80 A,
Messwertausfall/Wiederkehr, DI1/Simulation, ueberlappenden EEBus-Limits und
Wiederanlaeufen muss vor produktiver Freigabe am realen Geraet geprueft werden.
Das bekannte Session-/Fahrzeugproblem nach Ladepause gilt nicht als geloest.

Abnahmestand des Tests vom 2026-10-07: Vor der damaligen OTA wurden 10,43 kW
und 15,2 bis 15,6 A pro Phase bei 11.500 W Sollwert gemessen. Die damalige
Freigabe gilt nicht automatisch fuer neue Live-Eingriffe. Der dokumentierte
6-kW-Test erfuellt die Abnahme weiterhin nicht; Softwaretests ersetzen sie nicht.

Die lokale Abschlusspruefung hat eine Beobachtungsluecke im Abbruchwaechter
behoben: Liegen mehr als 5 s zwischen Regleraufrufen, beginnen Lade- und
Stillstandsbeobachtung neu. Eine unbeobachtete Zeitspanne bestaetigt weder
Ladung noch Ladeabbruch. Vorhandene Abbruchhistorie, Wiederanlaufwartezeit und
Sperre bleiben erhalten. Regressionstests verwenden fuer kontinuierliche
Beobachtungen Einsekundenmessungen und pruefen lange Luecken separat.

### Lesender Grenzwertabgleich

`tools/diagnostics/check_wallbox_limits.ps1 -WallboxHost <IP>` liest einmalig
`http://<IP>:12800/user/status`. Ausgewertet werden nur `maxLimit.current` und
`connectors[id=1].max.current`; `chargingRate` ist keine Regelquelle. Es gibt
keinen Scan, keine Schreibbefehle und keine automatische Konfigurationsaenderung.
Die Vergleichsannahmen 50 A Netzgrenze und 16 A Ladestrom lassen sich ueber
`-ExpectedGridLimitA` und `-ExpectedChargeLimitA` angeben. Die empirische
Reglerschwelle 47,4 A ist davon zu unterscheiden; Abweichungen erfordern
Bewertung und gegebenenfalls neue Kalibrierung, keine blinde Konstantenersetzung.

### Lokale Pruefung

Die CMake/CTest-Suite enthaelt `xemex_control`: Kalibrierung, Grenzwertprioritaet,
Boot und Messwertalter, Abbruchschutz, Timer-Ueberlauf und sichere Entsperrung.
`tests/wallbox_limits_test.ps1` prueft den HTTP-JSON-Parser offline mit acht
Fixtures. Der ESPHome-Task `Validate ESPHome firmware` kompiliert die Anbindung,
laedt aber nichts hoch. Die Hardware-Abnahme BD-24 bleibt offen.
