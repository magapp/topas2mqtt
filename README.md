# topas2mqtt

Syftet med det här projektet är att samla in mätvärden från Topas reningsverk och posta till en MQTT-server.

En Arduino (ESP32) används för att ansluta till Topas egna wifi, där ett gäng register läses från kontrollern. Därefter ansluter Arduino till ett riktigt wifi och postar data till en MQTT-server. En del register översätts när de postas. Det finns fortfarande register som är okänt hur de fungerar.

## Hårdvara
Jag kör det här på en ESP32 Wroom board. Just det här kortet har en RGB-led, en röd led och en knapp. Det går bra att köra på vilket kort som helst, bara det finns wifi och är en ESP32.

Knapp: pin 0
Röd led: pin 2
RGB-led driver: pin 16

## Funktioner
För att konfigurera wifi, mqtt-server och lite annat, håll in knappen vid uppstart. Då startas det upp ett nytt nätverk (AP) som heter "configure-<mac>" där du kan ansluta och ställa in allt.

Mjukvaran har också ArduinoOTA installerat så det går bra att uppdatera mjukvaran via IP. För att kunna debugga går det att telnetta in till IP, då visas en debug-konsol. Tryck `h` eller `?` för hjälp och `s` för status. Status visar också hur senaste avläsningen av Topas gick för varje block av register, med svarstid, antal försök och felorsak. Varje block läses upp till 3 gånger om det misslyckas. Anslutningen stängs varje gång Topas läses av.

Huvudelen består av en state-machine som i tur och ordning ansluter till internet (wifi), mqtt-server, skickar allt data, ansluter sedan till topas (wifi), hämtar data, paus, börja om, osv..

## Mqtt
Alla register som läses ut skickas till Mqtt-servern. Även översatta funktioner som t.ex. vattennivå.

```
## Register

Register 1-4 - Verksnummer, text med två tecken per register (låg byte först) -> serial_number

Register 64 Pr1 <state>
Register 69 Pr2 <state>
Register 70 Pr3 <state>
Register 71 Pr4 <state>
Register 72 Pr5 <state>
state:
   1: Manually (Manuellt)
   2: UV-lamp (UV-lampa)
   3: Chemicals (Flockningsmedel)
   4: Back-up blower (Kompressordrift sekundär kompressor)
   5: Emergency accumulation level (E101) (Bräddningsnivå i utjämningstank)
   6: Programable timer 1 (Programerbar timer)
   7: Programable timer 2 (Programerbar timer)
   8: Programable timer 3 (Programerbar timer)
   9: Interval timer 1 (Intervalltimer)
   10: Interval timer 2 (Intervalltimer)
   11: Float ACU (Flyta i utjämningstank)
   12: Float in Acc. without emergency level (Float in Acc. without emergency level)
   13: Indication of water discharge (Indication of water discharge)
   14: Chemicals 2 (Flockningsmedel 2)

Register 213 - Flödesmätare finns om låg byte != 0

Register 1002 - ECO-mode timer (i timmar) -> setting_eco_mode_timer
Register 1006 - max aktivace tank level in cm (processtank?)
Register 1009 - max akumlace tank level in cm (akumulatortank)
Register 1018 - Inställning sedimentering (i minuter) -> setting_sedimentation_time
Register 1021 - Max avslamningstid (i minuter) -> setting_max_desalination_time
Register 1024 - Regleringsintervall (i dagar) -> setting_regulation_interval
Register 1025 - Föroreningskoefficient (i %) -> setting_contamination_factor
Register 1027 - Skala för flöden: skala = 10^värde (värde 0-3)
Register 1034 - Max tid för tömning (i minuter) -> setting_max_drain_time
Register 1035 - Max tid för hydraulisk överbelastning (i minuter) -> setting_max_overload_time
Register 1036 - Max recirkulationstid vid denitrifiering (i minuter) -> setting_max_denitri_recirculation_time
Register 1037 - Råvattenpump prestandakontroll (i minuter) -> setting_raw_water_pumping_time
Register 1040 - Tankstorlek flockningsmedel (i 0,1 liter, 0 = finns inte) -> chemical_tank_capacity
Register 1041 - Kapacitet doseringspump (i ml/min) -> chemical_pump_performance
Register 1042 - Dosering (i ml/m3) -> chemical_dose
Register 1043 - Minimumnivå i processtank för att dosera (i % mellan min och max) -> chemical_min_process_tank_level
Register 1044 - Bit 2 (värde 2) = sandfilter finns -> sand_filter
Register 1048 - Tankstorlek flockningsmedel 2 (i 0,1 liter, 0 = finns inte, 65535 = delad tank) -> chemical2_tank_capacity, chemical_tank_shared

Register 10000 - Status, bit 4 (värde 8) = det finns signaler att läsa i 10112-10113
Register 10003 - Klocka, hög byte = timme, låg byte = minut -> clock
Register 10004 - Klocka, sekund -> clock
Register 10005 - Datum, bit 1-5 = dag, bit 6-9 = månad, bit 10-16 = år sedan 2000 -> clock

Register 10007 output/intput
1     - bit 1 - DM Kompressordrift
2     - bit 2 - Pr1
4     - bit 3 - V1o Utjämningstank -> v1o_ackumulator_tank
!4    - bit ^3 - V1c Procersstank
8     - bit 4 - V2o Tömning renat vatten
!8    - bit ^4 - V2c ?
16     - bit 5 - V3o Dekanterfyllning -> v3o_decanter_filling
!16    - bit ^5 - V3c ?
32     - bit 6 - V4o Avslammning
!32    - bit ^6 - V4c ?
64     - bit 7 - Pr2 Bräddningsnivå i utjämningstank -> pr2_level_ackumulator_tank
128    - bit 8 - Pr3 Bräddningsnivå i utjämningstank -> pr3_level_ackumulator_tank
256    - bit 9 - Pr4 UV-lampa
512    - bit 10 - Pr5 Flockningsmedel
1024   - bit 11 - Input D1
2048   - bit 12 - Input D2
4096   - bit 13 - Input D3
8192   - bit 14 - Input D4

Register 10058 - GSM
  Låg byte: signalstyrka, 30 = 100% -> gsm_signal (i %)
  Hög byte: 1 = Offline, 2 = Online, 3 = Reset, 4 = Recovery -> gsm_state

Register 10112-10113 - Signaler S1-S10, 32 bitar (10112 = låga delen), två bitar per signal -> signal_s<1-10>
  0 = Off, 1 = Warning (varning), 2 = Failure (fel), 3 = Emergency (haveri)
  Läses bara om bit 4 är satt i 10000, annars skickas alla som Off

Register 11000 - Current aktivace tank level in cm (processtank?)
Register 11001 - Current akumlace tank level in cm (akumulatortank)
Register 11002 - Current capacity in percent / 10 (100 = 10%)
Register 11003 - Current phase
   phase:
        0: Performing Activation (Fyllnings av processtank)
        1: Sedimentation (Sedimentering)
        2: Filling the decanter (Dekanterfyllning)
        3: Desalination (Avslamning)
        4: Draining (Tömning renat vatten)
        5: Denitri. fulfillment (Denitrifiering fyllning av processtank)
        6: Denitri. sedimentation (Denitrifiering sedimentering)
        7: Denitri. recirculation (Denitrifiering recirkulation)
        8: Triggering (Kör)

Register 11004 - Varaktighet i nuvarande fas (i minuter)
Register 11005 - Fastid fyllning av processtank (i minuter)
Register 11006 - Fastid sedimentering (i minuter)
Register 11007 - Fastid dekanterfyllning (i minuter) -> duration_decanter_filling
Register 11008 - Fastid avslamning (i minuter)
Register 11009 - Fastid tömning renat vatten (i minuter)
Register 11010 - Fastid denitrifiering fyllning av processtank (i minuter)
Register 11011 - Fastid denitrifiering sedimentering (i minuter)
Register 11012 - Fastid denitrifiering recirklulation (i minuter)

Register 11024-11025 - Renat vatten idag, 32 bitar i liter, 11024 = låga delen -> amount_cleared_water_today (i m3)
Register 11026 - Antal dagar i historiken
Register 11027-11046 - Renat vatten dag 1-10, två register per dag som ovan -> amount_cleared_water_day_<1-10> (i m3)

Register 11047 - Error state
  bit 1 - E107 - The desludging stage lasts longer than max time (Avslamningsfel processtank)
  bit 2 - E108 - Emergency water level in bio-reactor (Bräddnivå i processtank)
  bit 3 - E131 - Dosing container is nearly empty (Flockningsmedel snart slut)
  bit 4 - E133 - Dosing container 2 is nearlt empty (Flockningsmedel tank 2 snart slut)

Register 11048 - Error state
  bit 1 - E104 - Raw sewage water air-lift pump defect or increased wastewater inflow (Pumpfel råvattenpump)
  bit 2 - E105 - Long-term increased level in accumulation tank (Högt inflöde)
  bit 3 - E106 - Denitrification stage lasts longer than max time (Avslamningsfel vid denitrifikation)
  bit 4 - E130 - Dosing container is empty (Flockningsmedel behållare tom)
  bit 5 - E132 - Dosing continer 2 is empty (Flockningsmedel tank 2 behållare tom)
  bit 7 - E110 - Air pressure drop in ackumulator tank (Utjämningstank tryckfall)
  bit 8 - E111 - Air pressure drop in bio-reactor tank (Processtank tryckfall)
  bit 9 - E150 - Critical temperature of control unit (Avloppsreningsverket är överhettat)

Register 11049 - Error state
  bit 1 - E101 - Emergency water level in accumulation tank (Bräddningsnivå i utjämningstank)
  bit 2 - E102 - Air pressure drop (Tryckfall)
  bit 3 - E103 - The drainage state lasts longer than max time (Pumpfel renvattenpump)
  bit 14 - E003 (8192) - License not valid (Licensöverträdelse)
  bit 15 - E002 (16384) - Electricity power on (Ström återställt)
  bit 16 - E001 (32768) - Electricity power off (Strömavbrott)

Register 11050 - Hydraulisk prestanda (?)
Register 11051 - Mode -> mode
  Mode:
        0: Off
        1: Automatic
        2: Manual
        3: Service

Register 11052 - Kvar i tank för flockningsmedel (i 0,1 liter) -> chemical_remaining (i liter)
Register 11053 - Kvar i tank, bit 1-7 = %, bit 8-16 = dagar -> chemical_remaining_percent, chemical_remaining_days
Register 11054 - Analog ingång 1 (i 0,01 V) -> input_av1 (i V)
Register 11055 - Analog ingång 1 (i 0,01 mA) -> input_ai1 (i mA), input_ai1_temperature ((värde - 400) / 16 grader, om minst 4 mA)
Register 11056 - Analog ingång 2 (i 0,01 V) -> input_av2 (i V)
Register 11057 - Analog ingång 2 (i 0,01 mA) -> input_ai2 (i mA)
Register 11058 - Totalt renat vatten (värde * skala) -> total_cleared_water (i m3)
Register 11059 - Inflöde medel (värde * skala / 1000) -> average_inflow (i m3)
Register 11060 - Inflöde medel under regleringsintervall (värde * skala / 1000) -> average_inflow_regulation_interval (i m3)
Register 11062 - Maximalt dagligt inflöde (värde * skala / 1000) -> max_daily_inflow (i m3)
Register 11065 - Flödesmätare totalt (värde * skala) -> total_flow_meter (i m3), bara om flödesmätare finns
Register 11066 - Som 11052 för tank 2 -> chemical2_remaining
Register 11067 - Som 11053 för tank 2 -> chemical2_remaining_percent, chemical2_remaining_days
```

`->` visar vilket namn värdet får i MQTT. Värdet 65535 betyder oftast att värdet saknas eller är utanför området. De nya översättningarna ovan (de med `->`) skickas då inte. Värden för flockningsmedel skickas bara om tanken finns.

### Svarets format
Topas svarar med en hex-sträng, t.ex. `73 0B 00 F1 03 01 00 31 32 34 38 00 00 00 00 37 EA 87 DE 0D`:

```
73          Startbyte
0B 00       Längd från kommandot till och med datan
F1          Status, F1 = ok, FF = fel (då är byte 5, räknat från 0, felkoden)
03          Kommando, 3 = läs, 4 = skriv
01 00       Första registret, låg byte först
31 32 ...   Värden, 16 bitar per register, låg byte först
37 EA 87 DE Okänt, troligen kontrollsumma
0D          Slutbyte
```

Anropet (`l` = antal register, `i` = första registret, `p=1`, `d=0`) måste skickas i ett enda paket. Kommer parametrarna i ett eget paket efter HTTP-rubrikerna svarar Topas ibland med register 0 och längden från ett tidigare anrop.

Build:

arduino-cli compile --fqbn "esp32:esp32:esp32" --output-dir build .

python3 ~/Library/Arduino15/packages/esp32/hardware/esp32/3.1.3/tools/espota.py -r -i 192.168.6.161 -p 3232 -P 3233 -f build/topas2mqtt.ino.bin
