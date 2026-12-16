#include <EEPROM.h>
#include <WiFi.h>
#include <WiFiManager.h>    // https://github.com/tzapu/WiFiManager 
#include <StateMachine.h>   // https://github.com/jrullan/StateMachine
#include <neotimer.h>       // https://github.com/jrullan/neotimer
// #include <ESPmDNS.h>
#include <NetworkUdp.h>
#include <lwip/sockets.h>
#include <Print.h>
#include <ArduinoOTA.h>
#include <PubSubClient.h>
#include <HTTPClient.h>     // HttpClient
#include <Freenove_WS2812_Lib_for_ESP32.h>  // RGB driver

/* ----- Defines ----- */
#define PIN_LED 2
#define PIN_BUTTON 0
#define LED_RGB 16
#define OTA_PORT 3232
#define TELNET_PORT 23

#define LED_COLOR_WHITE 255, 255, 255
#define LED_COLOR_RED 255, 0, 0
#define LED_COLOR_OFF 0, 0, 0
#define LED_COLOR_BLUE 0, 0, 255
#define LED_COLOR_MAGENTA 255, 0, 255
#define LED_COLOR_YELLOW 255, 255, 0
#define LED_COLOR_VIOLET 238, 130, 238

#define LED_COLOR_GREEN_1 0, 50, 0
#define LED_COLOR_GREEN_2 0, 128, 0
#define LED_COLOR_GREEN_3 50, 205, 50
#define LED_COLOR_GREEN_4 0, 255, 0

#define LED_COLOR_BLUE_1 0, 0, 50
#define LED_COLOR_BLUE_2 0, 0, 128
#define LED_COLOR_BLUE_3 50, 50, 205
#define LED_COLOR_BLUE_4 0, 0, 255

#define LED_COLOR_YELLOW_1 100, 100, 0
#define LED_COLOR_YELLOW_2 128, 128, 0
#define LED_COLOR_YELLOW_3 205, 205, 50
#define LED_COLOR_YELLOW_4 255, 255, 0

#define LED_COLOR_ORANGE 255, 165, 0
#define LED_COLOR_PINK 255, 105, 180
#define LED_COLOR_RED_3 205, 50, 50

/* ----- EEPROM map ----- */
struct eeprom_storage {
  char wifi_ssid[32];
  char wifi_password[32];

  char topas_ssid[32];  
  char topas_password[32];
  char topas_url[90];

  char mqtt_server[30];
  char mqtt_username[30];
  char mqtt_password[30];
  uint16_t mqtt_server_port;

  uint16_t poll_interval;
  uint8_t send_registers;  // if != 0, send all registers to mqtt each cycle

} eeprom;

/* ----- Declare static variables ----- */

class MySerial: public Print {
    using Print::Print;   // Inheriting constructors
    public: 
    size_t write(uint8_t val) override;   // Overriding base functionality
    size_t write(const uint8_t *buffer, size_t size) override;   // Overriding base functionality
};
MySerial logger;

/* HTTPClient sends header and body in two separate packets. Topas sometimes answers before the body has arrived, and
   then uses register 0 and the length from an earlier request. Collect the request and send it all at once, when
   HTTPClient starts to wait for the response */
class TopasClient: public NetworkClient {
  public:
    using NetworkClient::write;
    size_t write(uint8_t val) override { return write(&val, 1); }
    size_t write(const uint8_t *buffer, size_t size) override {
      return request.concat((const char *)buffer, size) ? size : 0;
    }
    int available() override {
      if (request.length() > 0) {
        String data = request;
        request = "";
        NetworkClient::write((const uint8_t *)data.c_str(), data.length());
      }
      return NetworkClient::available();
    }

  private:
    String request;
};

/* Telnet server that greets each new client. Output is sent to all clients */
class TelnetConsole {
  public:
    void begin(void);
    void end(void);
    void loop(void);  // accept new clients
    bool connected(void);  // true if any client is connected
    int read(void);  // next character from any client, -1 if none
    Print &lastClient(void);  // client that sent the last character
    void stopLastClient(void);
    void write(const uint8_t *buffer, size_t size);

  private:
    /* Print to one single client */
    class ClientPrint: public Print {
      public:
        ClientPrint(TelnetConsole &console): console(console) {}
        size_t write(uint8_t val) override { return write(&val, 1); }
        size_t write(const uint8_t *buffer, size_t size) override { return console.writeClient(index, buffer, size); }
        uint8_t index = 0;
      private:
        TelnetConsole &console;
    };

    size_t writeClient(uint8_t index, const uint8_t *buffer, size_t size);

    static const uint32_t WRITE_TIMEOUT = 1000;  // ms before a client that doesn't receive is dropped
    static const uint8_t MAX_CLIENTS = 4;
    NetworkServer server = NetworkServer(TELNET_PORT);
    NetworkClient clients[MAX_CLIENTS];
    uint8_t skip[MAX_CLIENTS] = {0};  // telnet negotiation to ignore: 2 = command is next, 1 = option is next
    ClientPrint reply = ClientPrint(*this);
} telnet;

Freenove_ESP32_WS2812 rgb_driver = Freenove_ESP32_WS2812(1, LED_RGB, 0, TYPE_GRB);

WiFiClient wifiClient;
PubSubClient mqttClient(wifiClient);

WiFiManager wifiManager;
WiFiManagerParameter custom_mqtt_server("mqtt_server", "MQTT server");
WiFiManagerParameter custom_mqtt_username("mqtt_username", "MQTT username");
WiFiManagerParameter custom_mqtt_password("mqtt_password", "MQTT password");
WiFiManagerParameter custom_mqtt_server_port("mqtt_server_port", "MQTT server port");
WiFiManagerParameter custom_topas_ssid("topas_ssid", "Topas SSID");
WiFiManagerParameter custom_topas_password("topas_password", "Topas password (tom123456)");
WiFiManagerParameter custom_topas_url("topas_url", "Topas URL (http://www.topol.tom/status_read)");
WiFiManagerParameter custom_poll_interval("poll_interval", "Topas poll interval");

Neotimer timeoutTimer = Neotimer();  // General timeout timer used in states
Neotimer registerTableTimer = Neotimer();  // Timer that keeps track of TTL in register_table

/* Declare state machine */
StateMachine machine = StateMachine();
State* State_CheckButtonOnBoot = machine.addState([](){});
State* State_Configure = machine.addState(&startConfigurationManager);
State* State_SetupWifi = machine.addState(&setupWifi);
State* State_SetupStream = machine.addState(&setupStream);
State* State_SetupMqtt = machine.addState(&setupMqtt);
State* State_SendMqttReportRegisters = machine.addState(&sendMqttReportRegisters);
State* State_SendMqttReportParsed = machine.addState(&sendMqttReportParsed);
State* State_SetupOta = machine.addState(&setupOta);

State* State_SetupWifiTopas = machine.addState(&setupWifiTopas);
State* State_DisconnectWifi = machine.addState(&disconnectWifi);
State* State_DisconnectWifiTopas = machine.addState(&disconnectWifiTopas);
State* State_ReadTopas = machine.addState(&readTopas);

State* State_RegisterTableTTL = machine.addState(&registerTableTTL);

State* State_SetupIdle = machine.addState(&setupIdle);
State* State_Idle = machine.addState(&idle);
State* State_EepromSave = machine.addState(&saveEeprom);
State* State_Error = machine.addState(&error);

/* Static variables */
uint16_t tick;  // Increased every loop, every ~10 mS
uint16_t tick_250;  // Increased every ~250 mS
uint16_t stateCounter;  // generic counter that can be used in states

/* Statistics shown in telnet status */
uint32_t idle_started;  // millis() when idle started
uint32_t topas_last_ok;  // millis() of last valid response from Topas
uint32_t topas_reads;  // number of read cycles since boot
int8_t topas_rssi;  // signal strength to Topas wifi in the latest read cycle
String topas_error;  // reason why the latest request failed

/* Topas variables */
const uint16_t DEFAULT_REG_TTL = 3600;  // Seconds before register has expired
const uint16_t MAX_PARSED_BUFFER = 20;
uint16_t register_table[500][3];  // Storage for max 500 registers [0] = reg, [1] = value, [2] = ttl

const uint8_t TOPAS_MAX_ATTEMPTS = 3;  // per block of registers
const uint16_t TOPAS_START_DELAY = 3000;  // ms from wifi is connected to first request
const uint16_t TOPAS_REQUEST_DELAY = 1000;  // ms between requests
const uint16_t TOPAS_RETRY_DELAY = 2000;  // ms before a failed request is sent again
const uint32_t TOPAS_READ_TIMEOUT = 120000;  // ms, max time for a complete read cycle

/* Blocks of registers to read from Topas, and the result of the latest read cycle */
struct topas_block {
  uint16_t reg;  // first register
  uint16_t count;
  uint8_t attempts;
  bool ok;
  uint16_t duration;  // ms for the latest attempt
  String error;  // reason for the latest failed attempt
} topas_blocks[] = {
  {1, 4}, {64, 9}, {213, 1}, {1002, 47}, {11050, 18}, {10000, 8}, {11000, 50}, {10058, 1},
  {10112, 2},  // signals, must be after 10000
};
const uint8_t TOPAS_BLOCKS = sizeof(topas_blocks) / sizeof(topas_blocks[0]);
uint8_t topas_block_index;  // block to read next
uint32_t topas_next_request;  // millis() when next request is sent

struct parsed_register {
  String value;
  String data;
};

/* ----- Setup ----- */
void setup() {

  /* Setup transitions for states */
  State_CheckButtonOnBoot->addTransition(&checkButtonPressed, State_Configure);
  State_CheckButtonOnBoot->addTransition(&checkButtonNotPressed, State_SetupWifi);

  State_SetupWifi->addTransition(&checkSetupWifi, State_SetupStream);
  State_SetupWifi->addTransition(&waitTimeout, State_Error);

  State_SetupStream->addTransition(&waitTimeout, State_SetupOta);
  State_SetupStream->addTransition(&waitStreamConnected, State_SetupOta);

  State_SetupOta->addTransition(&waitTimeout, State_SetupMqtt);

  /* Report mqtt */
  State_SetupMqtt->addTransition(&checkSetupMqtt, State_SendMqttReportParsed);
  State_SetupMqtt->addTransition(&waitTimeout, State_Error);
  State_SendMqttReportParsed->addTransition(&checkMqttReportRegisters, State_SendMqttReportRegisters);
  State_SendMqttReportRegisters->addTransition(&checkSendRegisters, State_SetupIdle);
  State_SendMqttReportRegisters->addTransition(&checkMqttReportRegisters, State_SetupIdle);

  /* Idle */
  State_SetupIdle->addTransition(&checkTrue, State_Idle);
  State_Idle->addTransition(&checkMqttNotConnected, State_SetupMqtt);  // if connection is lost, reconnect
  State_Idle->addTransition(&waitRegisterTableTimeout, State_RegisterTableTTL);  // every second, maintain register_table TTL
  State_Idle->addTransition(&waitTimeout, State_DisconnectWifi);

  State_RegisterTableTTL->addTransition(&checkTrue, State_Idle);

  State_DisconnectWifi->addTransition(&waitTimeout, State_SetupWifiTopas);

  State_SetupWifiTopas->addTransition(&checkSetupWifi, State_ReadTopas);
  State_SetupWifiTopas->addTransition(&waitTimeout, State_Error);

  State_ReadTopas->addTransition(&waitTimeout, State_DisconnectWifiTopas);
  State_ReadTopas->addTransition(&checkTopasDone, State_DisconnectWifiTopas);
  State_DisconnectWifiTopas->addTransition(&waitTimeout, State_SetupWifi);

  State_EepromSave->addTransition(&waitTimeout, State_Error);

  /* Initialize pins */
  pinMode(PIN_LED, OUTPUT);
  pinMode(PIN_BUTTON, INPUT_PULLUP); 
  led(false);

  rgb_driver.begin();
  rgb_driver.setBrightness(10);
  ledRGB(LED_COLOR_OFF);

  /* Read storage from EEPROM */
  EEPROM.begin(sizeof(eeprom));
  EEPROM.get(0, eeprom);

  clearRegisterTable();

  /* Setup serial port and flush */
  Serial.begin(115200);
  Serial.println("SETUP: Flush");
  Serial.flush();
  Serial.println("SETUP: Starting");
}

/* ----- Main loop ----- */
void loop() {
  ArduinoOTA.handle();
  machine.run();
  telnet.loop();
  processCommands();
  mqttClient.loop();

  tick++;
  if (tick % 25 == 0){
    tick_250++;
  }
  delay(10);
}

/* --- States ---- */

void error(void) {
  /*  Error state, restart */
  ledRGB(LED_COLOR_RED);
  logger.println("Error state, restarting");
  ESP.restart();
}

/* Setup wifi */
void setupWifi(void) {
  if (machine.executeOnce) {
    logger.println("Wifi: SSID '" + String(eeprom.wifi_ssid) + "'");
    logger.println("Wifi: Pwd '" + String(eeprom.wifi_password) + "'");
    logger.println("Wifi: Connecting");

    WiFi.begin(eeprom.wifi_ssid, eeprom.wifi_password);
    
    timeoutTimer.set(30000);  // timeout if not connected within this time
    timeoutTimer.start();
  }
  rgbBlink(LED_COLOR_GREEN_4);
}

/* Setup wifi Topas */
void setupWifiTopas(void) {
  if (machine.executeOnce) {
    logger.println("Topas: SSID '" + String(eeprom.topas_ssid) + "'");
    logger.println("Topas: Pwd '" + String(eeprom.topas_password) + "'");
    logger.println("Topas: Connecting Wifi");

    WiFi.begin(eeprom.topas_ssid, eeprom.topas_password);
    
    timeoutTimer.set(30000);  // timeout if not connected within this time
    timeoutTimer.start();
  }
  rgbBlink(LED_COLOR_GREEN_4);
}

void disconnectWifi(void) {
  if (machine.executeOnce) {
    timeoutTimer.set(5000);
    timeoutTimer.start();
    stateCounter = 0;
    return;
  }

  switch(stateCounter) {
    case 200:
      {
        /* Clean disconnect: broker discards the last will, so online stays 1 between cycles */
        if (mqttClient.connected()) {
          mqttClient.disconnect();
        }
      }
      break;

    case 300:  
      logger.println("Wifi: Disconnecting");
      break;

    case 250:
      telnet.end();
      break;

    case 350:
      WiFi.disconnect();
  }
  rgbBlink(LED_COLOR_GREEN_1);
  stateCounter++;
}

void disconnectWifiTopas(void) {
  if (machine.executeOnce) {
    timeoutTimer.set(3000);
    timeoutTimer.start();
    logger.println("Wifi: Disconnecting");
    WiFi.disconnect();
    return;
  }
  rgbBlink(LED_COLOR_GREEN_1);
}

void readTopas(void) {
  if (machine.executeOnce) {
    logger.println("Topas: Read data");
    timeoutTimer.set(TOPAS_READ_TIMEOUT);
    timeoutTimer.start();
    topas_reads++;
    topas_rssi = WiFi.RSSI();
    topas_block_index = 0;
    topas_next_request = millis() + TOPAS_START_DELAY;
    for (uint8_t i = 0; i < TOPAS_BLOCKS; i++) {
      topas_blocks[i].attempts = 0;
      topas_blocks[i].ok = false;
      topas_blocks[i].duration = 0;
      topas_blocks[i].error = "";
    }
    clearRegisterTable();  // only report values from the latest read, never old ones
    return;
  }

  rgbBlink(LED_COLOR_PINK);

  // Max one request each cycle
  if (topas_block_index >= TOPAS_BLOCKS || (int32_t)(millis() - topas_next_request) < 0) {
    return;
  }

  struct topas_block &block = topas_blocks[topas_block_index];
  if (block.reg == 10112 && !hasSignals()) {
    topas_block_index++;
    return;
  }

  uint32_t started = millis();
  block.attempts++;
  block.ok = getSaveRegistry(block.reg, block.count);
  block.duration = millis() - started;
  if (!block.ok) {
    block.error = topas_error;
    logger.println("Topas: register " + String(block.reg) + " attempt " + String(block.attempts) + " failed, " + topas_error);
  }
  if (block.ok || block.attempts >= TOPAS_MAX_ATTEMPTS) {
    topas_block_index++;
  }
  topas_next_request = millis() + (block.ok ? TOPAS_REQUEST_DELAY : TOPAS_RETRY_DELAY);
}

/* Signals are only available when bit 4 is set in the status register */
bool hasSignals(void) {
  uint16_t status = 0;
  return getRegister(10000, status) && (status & 8);
}

void clearRegisterTable(void) {
  memset(register_table, 0, sizeof(register_table));
}

void registerTableTTL(void) {
  // Decrease TTL for registers saved in memory and remove expired registers
  for (uint16_t i = 0; i < (sizeof(register_table) / sizeof(register_table[0])); i++) {
    // uint16_t reg = register_table[i][0];
    // uint16_t value = register_table[i][1];
    // uint16_t ttl = register_table[i][2];
    if (register_table[i][0] != 0) {
      //logger.println("REG: " + String(register_table[i][0]) + "=" + String(register_table[i][1]) + " ttl: " + String(register_table[i][2]));
      if (register_table[i][2] > 0) {
        register_table[i][2] = register_table[i][2] - 1;
        if (register_table[i][2] == 0) {
          logger.println("REG: expire " + String(register_table[i][0]));
          register_table[i][0] = 0;
          register_table[i][1] = 0;
        }
      }
    }
  }
  return;
}

void setupStream(void) {
  if (machine.executeOnce) {
    telnet.begin();
    logger.println("Stream: Setup");
    logger.println("Stream: Waiting for client");
    // dummy wait so client has time to connect
    timeoutTimer.set(5000);
    timeoutTimer.start();
  }
  rgbBlink(LED_COLOR_BLUE_1);
}

void setupOta(void) {
  if (machine.executeOnce) {
    logger.println("OTA: Setup");
    ArduinoOTA.setPort(OTA_PORT);
    // ArduinoOTA.setHostname("myesp32");
    //ArduinoOTA.setPassword("");
  
    ArduinoOTA.onStart([]() {
      String type;
      if (ArduinoOTA.getCommand() == U_FLASH) {
        type = "sketch";
      } else {  // U_SPIFFS
        type = "filesystem";
      }
      
      // NOTE: if updating SPIFFS this would be the place to unmount SPIFFS using SPIFFS.end()
      logger.println("OTA: Start updating " + type);
      ledRGB(LED_COLOR_RED);
      })
      .onEnd([]() {
        logger.println("");
        logger.println("OTA: End");
        telnet.end();
      })
      .onProgress([](unsigned int progress, unsigned int total) {
        if (progress % 1000 == 0) {
          logger.println("OTA: Progress: " + String(progress) + "/" + String(total));
        }
      })
      .onError([](ota_error_t error) {
        logger.printf("OTA: Error[%u]: ", error);
        if (error == OTA_AUTH_ERROR) {
          logger.println("OTA: Auth Failed");
        } else if (error == OTA_BEGIN_ERROR) {
          logger.println("OTA: Begin Failed");
        } else if (error == OTA_CONNECT_ERROR) {
          logger.println("OTA: Connect Failed");
        } else if (error == OTA_RECEIVE_ERROR) {
          logger.println("OTA: Receive Failed");
        } else if (error == OTA_END_ERROR) {
          logger.println("OTA: End Failed");
        }
    });
    ArduinoOTA.begin();

    timeoutTimer.set(3000);  // wait 3 seconds before continue
    timeoutTimer.start();
  }
  rgbBlink(LED_COLOR_BLUE_3);
}

/* Setup mqtt */
void setupMqtt(void) {
  if (machine.executeOnce) {
    logger.println("MQTT: '" + String(eeprom.mqtt_server) + "'");
    mqttClient.setServer(eeprom.mqtt_server, eeprom.mqtt_server_port);
    //mqttClient.setCallback(mqttCallback);

    timeoutTimer.set(30000);
    timeoutTimer.start();
  }

  rgbBlink(LED_COLOR_YELLOW_2);
}

uint16_t publish_register_index;  // static to keep track of published registers

void sendMqttReportRegisters(void) {
  if (machine.executeOnce) {
    logger.println("MQTT: Send registers");
    publish_register_index = 0;
  }
  rgbBlink(LED_COLOR_MAGENTA);

  if (tick % 10 == 0) {  // every 100 mS

    // uint16_t reg = register_table[publish_register_index][0];
    // uint16_t value = register_table[publish_register_index][1];
    // uint16_t ttl = register_table[publish_register_index][2];

    for (; publish_register_index < (sizeof(register_table) / sizeof(register_table[0])); publish_register_index++) {
      if (register_table[publish_register_index][0] == 0) {
        continue;  // if empty, get next
      }
      led(true);
      String topic = getTopic("register/");
      topic += String(register_table[publish_register_index][0]);
      mqttClient.publish(topic.c_str(), String(register_table[publish_register_index][1]).c_str());
      led(false);
      publish_register_index++;
      break;
    } 
  }
}

void sendMqttReportParsed(void) {
  if (machine.executeOnce) {
    logger.println("MQTT: Send parsed");
    publish_register_index = 0;
  }
  rgbBlink(LED_COLOR_MAGENTA);

  if (tick % 10 == 0) {  // every 100 mS

    // uint16_t reg = register_table[publish_register_index][0];
    // uint16_t value = register_table[publish_register_index][1];
    // uint16_t ttl = register_table[publish_register_index][2];


    for (; publish_register_index < (sizeof(register_table) / sizeof(register_table[0])); publish_register_index++) {
      if (register_table[publish_register_index][0] == 0) {
        continue;  // if empty, get next
      }

      struct parsed_register list_of_parsed_registers[MAX_PARSED_BUFFER];  // max nbr of entries
      parseTopasRegiser(register_table[publish_register_index][0], register_table[publish_register_index][1], list_of_parsed_registers);

      for (uint8_t i = 0; i<MAX_PARSED_BUFFER; i++) {
        if (list_of_parsed_registers[i].data == "") {
          continue;
        }
        led(true);
        String topic = getTopic(list_of_parsed_registers[i].data);
        logger.println("MQTT: " + topic + " = " + String(list_of_parsed_registers[i].value));
        mqttClient.publish(topic.c_str(), String(list_of_parsed_registers[i].value).c_str());
        led(false);
      }
      publish_register_index++;
      break;
    } 
  }
}

bool checkMqttReportRegisters(void) {
  return publish_register_index >= (sizeof(register_table) / sizeof(register_table[0]));
}

bool checkSendRegisters(void) {
  // If send_register is true, dont change state
  return eeprom.send_registers == 0;
}

bool checkTopasDone(void) {
  return topas_block_index >= TOPAS_BLOCKS;
}

void startConfigurationManager(void) {
  ledRGB(LED_COLOR_WHITE);
  wifiManager.setTitle("Topas2mqtt");

  custom_mqtt_server.setValue(eeprom.mqtt_server, 30);
  wifiManager.addParameter(&custom_mqtt_server);
  custom_mqtt_username.setValue(eeprom.mqtt_username, 30);
  wifiManager.addParameter(&custom_mqtt_username);
  custom_mqtt_password.setValue(eeprom.mqtt_password, 30);
  wifiManager.addParameter(&custom_mqtt_password);
  custom_mqtt_server_port.setValue(String(eeprom.mqtt_server_port).c_str(), 5);
  wifiManager.addParameter(&custom_mqtt_server_port);

  custom_topas_ssid.setValue(eeprom.topas_ssid, 32);
  wifiManager.addParameter(&custom_topas_ssid);
  custom_topas_password.setValue(eeprom.topas_password, 32);
  wifiManager.addParameter(&custom_topas_password);
  custom_topas_url.setValue(eeprom.topas_url, 90);
  wifiManager.addParameter(&custom_topas_url);

  custom_poll_interval.setValue(String(eeprom.poll_interval).c_str(), 5);
  wifiManager.addParameter(&custom_poll_interval);

  wifiManager.setDebugOutput(true, WM_DEBUG_NOTIFY );
  logger.println("CONFIG: starting portal");

  WiFi.begin();
  String ap_name = "configure-";
  ap_name += String(WiFi.macAddress());
  ap_name.replace(":", "");

  wifiManager.setSaveConfigCallback(saveConfigCallback);

  if (!wifiManager.startConfigPortal(ap_name.c_str())) {
    logger.println("SETUP: failed");
    machine.transitionTo(State_Error);
  }
  ledRGB(LED_COLOR_OFF);
}

/* ----- Transitions ----- */

bool checkSetupWifi(void) {
  if (WiFi.status() == WL_CONNECTED) {
    logger.print("Wifi: Connected, IP: ");
    logger.println(WiFi.localIP());
    ledRGB(LED_COLOR_OFF);
    return true;
  }
  return false;
}

bool checkSetupMqtt(void) {
  if (mqttClient.connected()) {
    logger.println("MQTT: Connected");
    mqttClient.publish(getTopic("online").c_str(), "1", true);  // retained, once per connection
    // mqttClient.subscribe(getTopic("command").c_str());
    ledRGB(LED_COLOR_OFF);
    return true;
  }

  if (tick % 500 == 0) {  // reconnect every 5:th second
    String client_id = "topas-";
    client_id += String(WiFi.macAddress());
    client_id.replace(":", "");

    /* Last will: broker sets online to 0 if the connection is lost unexpectedly (QoS 1, retained) */
    String will_topic = getTopic("online");
    if (!mqttClient.connect(client_id.c_str(), eeprom.mqtt_username, eeprom.mqtt_password, will_topic.c_str(), 1, true, "0")) {
      logger.println("MQTT: " + String(mqttClient.state()));
    }
  }
  return false;
}

bool checkMqttNotConnected(void) {
  if (mqttClient.connected()) {
    return false;
  } 
  logger.println("MQTT: Lost connection");
  return true;
}

bool checkTrue(void) {
  return true;
}

bool waitTimeout(void) {
  if (timeoutTimer.done()) {
    logger.println("Timer: timeout");
    ledRGB(LED_COLOR_OFF);
    return true;
  }
  return false;
}

bool waitRegisterTableTimeout(void) {
  if (registerTableTimer.done()) {
    return true;
  }
  return false;
}

bool checkButtonPressed(void) {
  return digitalRead(PIN_BUTTON) == 0;  // 0 = pressed
}
bool checkButtonNotPressed(void) {
  return digitalRead(PIN_BUTTON) == 1;  // 1 = not pressed
}

bool waitStreamConnected(void) {
  return telnet.connected();  // wait until client connects
}

/* ----- Callbacks ----- */
void saveConfigCallback () {
  logger.println("CONFIG: Save config");

  logger.println("CONFIG: ssid " + wifiManager.getWiFiSSID());
  memset(eeprom.wifi_ssid, 0, sizeof(eeprom.wifi_ssid)); 
  strncpy(eeprom.wifi_ssid, wifiManager.getWiFiSSID().c_str(), sizeof(eeprom.wifi_ssid));

  logger.println("CONFIG: pwd " + wifiManager.getWiFiPass());
  memset(eeprom.wifi_password, 0, sizeof(eeprom.wifi_password)); 
  strncpy(eeprom.wifi_password, wifiManager.getWiFiPass().c_str(), sizeof(eeprom.wifi_password));

  logger.println("CONFIG: MQTT server " + String(custom_mqtt_server.getValue()));
  memset(eeprom.mqtt_server, 0, sizeof(eeprom.mqtt_server)); 
  strncpy(eeprom.mqtt_server, custom_mqtt_server.getValue(), sizeof(eeprom.mqtt_server));

  logger.println("CONFIG: MQTT username " + String(custom_mqtt_username.getValue()));
  memset(eeprom.mqtt_username, 0, sizeof(eeprom.mqtt_username)); 
  strncpy(eeprom.mqtt_username, custom_mqtt_username.getValue(), sizeof(eeprom.mqtt_username));

  logger.println("CONFIG: MQTT password " + String(custom_mqtt_password.getValue()));
  memset(eeprom.mqtt_password, 0, sizeof(eeprom.mqtt_password)); 
  strncpy(eeprom.mqtt_password, custom_mqtt_password.getValue(), sizeof(eeprom.mqtt_password));

  logger.println("CONFIG: MQTT port " + String(custom_mqtt_server_port.getValue()));
  eeprom.mqtt_server_port = String(custom_mqtt_server_port.getValue()).toInt();

  logger.println("CONFIG: topas ssid " + String(custom_topas_ssid.getValue()));
  memset(eeprom.topas_ssid, 0, sizeof(eeprom.topas_ssid)); 
  strncpy(eeprom.topas_ssid, custom_topas_ssid.getValue(), sizeof(eeprom.topas_ssid));

  logger.println("CONFIG: topas password " + String(custom_topas_password.getValue()));
  memset(eeprom.topas_password, 0, sizeof(eeprom.topas_password)); 
  strncpy(eeprom.topas_password, custom_topas_password.getValue(), sizeof(eeprom.topas_password));

  logger.println("CONFIG: topas url " + String(custom_topas_url.getValue()));
  memset(eeprom.topas_url, 0, sizeof(eeprom.topas_url)); 
  strncpy(eeprom.topas_url, custom_topas_url.getValue(), sizeof(eeprom.topas_url));

  logger.println("CONFIG: Poll interval  " + String(custom_poll_interval.getValue()));
  eeprom.poll_interval = String(custom_poll_interval.getValue()).toInt();

  machine.transitionTo(State_EepromSave);
}

void saveEeprom(void) {
  if (machine.executeOnce) {
    EEPROM.put(0, eeprom);
    delay(100);
    EEPROM.commit();
    logger.println("EEPROM: Saved");
    timeoutTimer.set(3000);
    timeoutTimer.start();
  }
  rgbBlinkSlow(LED_COLOR_RED_3);
}

void setupIdle(void) {
  logger.println("IDLE");
  idle_started = millis();
  timeoutTimer.set(eeprom.poll_interval * 1000);  // wait until connect to Topas
  timeoutTimer.start();
}

void idle(void) {
  if (machine.executeOnce) {
    registerTableTimer.set(1000);
    registerTableTimer.start();
  }

  rgbBlinkSlow(LED_COLOR_GREEN_4);
}

/* ----- Telnet console ----- */

void processCommands(void) {
  int command = telnet.read();
  if (command <= ' ') {
    return;  // nothing received, or line break/space
  }
  Print &out = telnet.lastClient();

  switch (command) {
    case 'h':
    case '?':
      printHelp(out);
      break;
    case 's':
      printStatus(out);
      break;
    case 'v':
      printValues(out);
      break;
    case 'l':
      printRegisters(out);
      break;
    case 'i':
      logger.println("Idle state");
      machine.transitionTo(State_Idle);
      break;
    case 't':
      logger.println("Toggle send_register");
      if (eeprom.send_registers == 0) {
        eeprom.send_registers = 1;
      } else {
        eeprom.send_registers = 0;
      } 
      machine.transitionTo(State_EepromSave);
      break;
    case 'r':
      logger.println("Restarting");
      delay(100);
      telnet.end();
      delay(100);
      ESP.restart();
      break;
    case 'q':
      out.print("Bye\r\n");
      telnet.stopLastClient();
      break;
    default:
      if (command < 127) {
        out.printf("Unknown command '%c', press h for help\r\n", command);
      }
  }
}

void printBanner(Print &out) {
  out.print("\r\n"
    "  _                        ____                  _   _\r\n"
    " | |_ ___  _ __   __ _ ___|___ \\ _ __ ___   __ _| |_| |_\r\n"
    " | __/ _ \\| '_ \\ / _` / __| __) | '_ ` _ \\ / _` | __| __|\r\n"
    " | || (_) | |_) | (_| \\__ \\/ __/| | | | | | (_| | |_| |_\r\n"
    "  \\__\\___/| .__/ \\__,_|___/_____|_| |_| |_|\\__, |\\__|\\__|\r\n"
    "          |_|                                 |_|\r\n\r\n");
  out.printf("  Built %s %s, up %s\r\n", __DATE__, __TIME__, formatDuration(millis() / 1000).c_str());
  out.print("  Press h for help, s for status\r\n"
    "  Note: the connection closes each time Topas is read\r\n\r\n");
}

void printHelp(Print &out) {
  out.print("\r\n--- Help -------------------------------\r\n"
    "  h, ?  Show this help\r\n"
    "  s     Show status\r\n"
    "  v     Show translated values\r\n"
    "  l     List raw registers\r\n"
    "  i     Go to idle state\r\n"
    "  t     Toggle sending of raw registers to MQTT (saves and restarts)\r\n"
    "  r     Restart\r\n"
    "  q     Close this connection\r\n\r\n");
}

void printRow(Print &out, const char *label, const String &value) {
  out.printf("  %-16s %s\r\n", label, value.c_str());
}

void printStatus(Print &out) {
  uint32_t now = millis();

  out.print("\r\n--- Device -----------------------------\r\n");
  printRow(out, "Firmware", String(__DATE__) + " " + __TIME__);
  printRow(out, "Uptime", formatDuration(now / 1000));
  printRow(out, "Last reset", resetReasonToText());
  printRow(out, "Free memory", String(ESP.getFreeHeap() / 1024) + " kB (lowest " + String(ESP.getMinFreeHeap() / 1024) + " kB)");
  printRow(out, "State", machineStateToText());

  out.print("\r\n--- Wifi -------------------------------\r\n");
  printRow(out, "SSID", WiFi.SSID());
  printRow(out, "IP", WiFi.localIP().toString());
  printRow(out, "Signal", String(WiFi.RSSI()) + " dBm");
  printRow(out, "MAC", WiFi.macAddress());

  out.print("\r\n--- MQTT -------------------------------\r\n");
  printRow(out, "Server", String(eeprom.mqtt_server) + ":" + String(eeprom.mqtt_server_port));
  printRow(out, "Connected", mqttClient.connected() ? String("yes") : "no (code " + String(mqttClient.state()) + ")");
  printRow(out, "Topic", getTopic("#"));
  printRow(out, "Send registers", eeprom.send_registers ? "on" : "off");

  out.print("\r\n--- Topas ------------------------------\r\n");
  printRow(out, "SSID", eeprom.topas_ssid);
  printRow(out, "Password", eeprom.topas_password);
  printRow(out, "URL", eeprom.topas_url);
  printRow(out, "Poll interval", formatDuration(eeprom.poll_interval));
  printRow(out, "Reads since boot", String(topas_reads));
  if (topas_reads > 0) {
    printRow(out, "Signal", String(topas_rssi) + " dBm (at latest read)");
  }
  printRow(out, "Last response", topas_last_ok ? formatDuration((now - topas_last_ok) / 1000) + " ago" : String("none since boot"));
  if (machine.currentState == State_Idle->index) {
    uint32_t interval = eeprom.poll_interval * 1000UL;
    uint32_t elapsed = now - idle_started;
    printRow(out, "Next read", elapsed < interval ? "in " + formatDuration((interval - elapsed) / 1000) : String("now"));
  }
  printRow(out, "Registers", String(countRegisters()));

  if (topas_reads > 0) {
    out.print("\r\n--- Latest read from Topas -------------\r\n");
    for (uint8_t i = 0; i < TOPAS_BLOCKS; i++) {
      String label = String(topas_blocks[i].reg);
      if (topas_blocks[i].count > 1) {
        label += "-" + String(topas_blocks[i].reg + topas_blocks[i].count - 1);
      }
      printRow(out, label.c_str(), topasBlockToText(i));
    }
  }
  out.print("\r\n");
}

/* Result of the latest read of a block, e.g. "ok, 120 ms, attempt 2 (read Timeout)" */
String topasBlockToText(uint8_t index) {
  const struct topas_block &block = topas_blocks[index];
  if (block.attempts == 0) {
    uint16_t status = 0;
    if (block.reg == 10112 && getRegister(10000, status) && !(status & 8)) {
      return "not needed, no signals";
    }
    return "not read";
  }
  if (!block.ok) {
    return "FAILED, " + String(block.duration) + " ms, " + String(block.attempts) + " attempts (" + block.error + ")";
  }
  String text = "ok, " + String(block.duration) + " ms";
  if (block.attempts > 1) {
    text += ", attempt " + String(block.attempts) + " (" + block.error + ")";
  }
  return text;
}

void printValues(Print &out) {
  out.print("\r\n--- Values -----------------------------\r\n");
  if (countRegisters() == 0) {
    out.print("  No values read from Topas yet\r\n");
  }
  for (uint16_t i = 0; i < (sizeof(register_table) / sizeof(register_table[0])); i++) {
    if (register_table[i][0] == 0) {
      continue;
    }
    struct parsed_register parsed[MAX_PARSED_BUFFER];
    parseTopasRegiser(register_table[i][0], register_table[i][1], parsed);
    for (uint8_t j = 0; j < MAX_PARSED_BUFFER; j++) {
      if (parsed[j].data != "") {
        out.printf("  %-38s %s\r\n", parsed[j].data.c_str(), parsed[j].value.c_str());
      }
    }
  }
  out.print("\r\n");
}

void printRegisters(Print &out) {
  out.print("\r\n--- Registers --------------------------\r\n"
    "  Register   Value  TTL (s)\r\n");
  for (uint16_t i = 0; i < (sizeof(register_table) / sizeof(register_table[0])); i++) {
    if (register_table[i][0] != 0) {
      out.printf("  %8u  %6u  %7u\r\n", register_table[i][0], register_table[i][1], register_table[i][2]);
    }
  }
  out.printf("  Total: %u\r\n\r\n", countRegisters());
}

uint16_t countRegisters(void) {
  uint16_t count = 0;
  for (uint16_t i = 0; i < (sizeof(register_table) / sizeof(register_table[0])); i++) {
    if (register_table[i][0] != 0) {
      count++;
    }
  }
  return count;
}

/* Format seconds as e.g. "2d 03:04:05" */
String formatDuration(uint32_t seconds) {
  char buffer[24];
  snprintf(buffer, sizeof(buffer), "%lud %02lu:%02lu:%02lu", (unsigned long)(seconds / 86400), (unsigned long)(seconds / 3600 % 24),
    (unsigned long)(seconds / 60 % 60), (unsigned long)(seconds % 60));
  return String(buffer);
}

String resetReasonToText(void) {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:
      return "Power on";
    case ESP_RST_EXT:
      return "External reset";
    case ESP_RST_SW:
      return "Software restart";
    case ESP_RST_PANIC:
      return "Crash";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
      return "Watchdog";
    case ESP_RST_BROWNOUT:
      return "Brownout (low voltage)";
    default:
      return "Unknown";
  }
}

String machineStateToText(void) {
  int state = machine.currentState;
  if (state == State_Idle->index || state == State_SetupIdle->index || state == State_RegisterTableTTL->index) {
    return "Idle";
  }
  if (state == State_SetupStream->index) {
    return "Starting telnet";
  }
  if (state == State_SetupOta->index) {
    return "Starting OTA";
  }
  if (state == State_SetupMqtt->index) {
    return "Connecting to MQTT";
  }
  if (state == State_SendMqttReportParsed->index || state == State_SendMqttReportRegisters->index) {
    return "Sending to MQTT";
  }
  if (state == State_DisconnectWifi->index) {
    return "Disconnecting wifi";
  }
  if (state == State_EepromSave->index) {
    return "Saving settings";
  }
  return "Other (" + String(state) + ")";
}

void TelnetConsole::begin(void) {
  server.begin();
}

void TelnetConsole::end(void) {
  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    clients[i].stop();
  }
  if (server) {
    server.end();
  }
}

void TelnetConsole::loop(void) {
  if (!server) {
    return;
  }
  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    if (clients[i].connected() || clients[i].available() > 0) {
      continue;
    }
    clients[i].stop();
    clients[i] = server.accept();
    skip[i] = 0;
    if (clients[i].connected()) {
      ClientPrint out(*this);
      out.index = i;
      printBanner(out);
    }
  }
}

bool TelnetConsole::connected(void) {
  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    if (clients[i].connected()) {
      return true;
    }
  }
  return false;
}

int TelnetConsole::read(void) {
  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    while (clients[i].available() > 0) {
      int c = clients[i].read();
      if (c < 0) {
        break;
      }
      if (skip[i] == 2) {
        skip[i] = (c >= 251 && c <= 254) ? 1 : 0;  // only WILL, WONT, DO and DONT have an option
      } else if (skip[i] == 1) {
        skip[i] = 0;
      } else if (c == 255) {
        skip[i] = 2;
      } else {
        reply.index = i;
        return c;
      }
    }
  }
  return -1;
}

Print &TelnetConsole::lastClient(void) {
  return reply;
}

void TelnetConsole::stopLastClient(void) {
  clients[reply.index].stop();
}

void TelnetConsole::write(const uint8_t *buffer, size_t size) {
  for (uint8_t i = 0; i < MAX_CLIENTS; i++) {
    writeClient(i, buffer, size);
  }
}

/* NetworkClient::write can block for 10 seconds on every call if the client has stopped receiving (e.g. a sleeping
   computer). Use a short timeout and drop the client, so telnet never stalls the rest of the program */
size_t TelnetConsole::writeClient(uint8_t index, const uint8_t *buffer, size_t size) {
  NetworkClient &client = clients[index];
  size_t sent = 0;
  uint32_t started = millis();

  if (!client.connected()) {
    return 0;
  }
  while (sent < size) {
    int res = send(client.fd(), buffer + sent, size - sent, MSG_DONTWAIT);
    if (res > 0) {
      sent += res;
    } else if ((errno != EAGAIN && errno != EWOULDBLOCK) || millis() - started >= WRITE_TIMEOUT) {
      client.stop();
      break;
    } else {
      delay(5);
    }
  }
  return sent;
}

void led(bool state) {
  if (state) {
    digitalWrite(PIN_LED, HIGH);
  } else {
    digitalWrite(PIN_LED, LOW);
  }
}

void ledRGB(uint8_t r, uint8_t g, uint8_t b) {
  rgb_driver.setLedColorData(0, r, g, b);
  rgb_driver.show();   // Send color data to LED
}

void ledBlink(void) {
  led(tick_250 %2 == 0);  // Blink LED every 250 mS
}

void rgbBlink(uint8_t r, uint8_t g, uint8_t b) {
  if (tick_250 %2 == 0) {  // Blink LED every 250 mS
    ledRGB(r, g, b);
  } else {
    ledRGB(0, 0, 0);
  }
}

void rgbBlinkSlow(uint8_t r, uint8_t g, uint8_t b) {
  if (tick % 500 == 0 || tick % 500 == 1) {  
    ledRGB(r, g, b);
  } else {
    ledRGB(0, 0, 0);
  }
}

/* Override serial print */
size_t MySerial::write(uint8_t val) {
    telnet.write(&val, 1);
    return Serial.write(val);
}
size_t MySerial::write(const uint8_t *buffer, size_t size) {
    telnet.write(buffer, size);
    return Serial.write(buffer, size);
}

/* Generate topic for MQTT */
String getTopic(String t) {
  String topic = "topas/";
  topic += String(WiFi.macAddress());
  topic.replace(":", "");
  topic = topic + "/" + t;
  return topic;
}

/* ----- Topas functions ----- */

bool getSaveRegistry(uint16_t e, uint16_t t) {
  String http_data;  // Receive buffer for data from http request

  topas_error = "";
  http_data = fetchRegistry(e, t);
  if (http_data.length() == 0) {
    if (topas_error == "") {
      topas_error = "empty response";
    }
    logger.println("Topas: no data");
    return false;
  }
  if (!parseRegister(http_data, e, t)) {
    logger.println("Topas: problem parse");
    return false;
  }
  topas_last_ok = millis();
  return true;
}

String fetchRegistry(uint16_t e, uint16_t t) {
  TopasClient client;  // must be declared before http, which uses it until it is destroyed
  HTTPClient http;
  String http_data = "";

  if (http.begin(client, eeprom.topas_url)) {
    // http.addHeader("Content-Type", "application/x-www-form-urlencoded");

    logger.println(eeprom.topas_url);
    logger.println("HTTP: POST l=" + String(t) + " i=" + String(e));
    String postData = "l=" + String(t) + "&";
    postData += "p=1&";  // same as Topas own web page
    postData += "i=" + String(e) + "&";
    postData += "d=0";

    logger.println(postData);
    int httpCode = http.POST(postData);  // Make request
    logger.println("HTTP: " + String(httpCode));


    if (httpCode != HTTP_CODE_OK) {
      topas_error = httpCode < 0 ? "HTTP: " + http.errorToString(httpCode) : "HTTP status " + String(httpCode);
      logger.println("HTTP: Failed " + topas_error);
      return http_data;
    }

    http_data = http.getString();    //Get the response payload

    logger.println("HTTP: len: " + String(http_data.length()) + " data: " + String(http_data));
    http.end();
  }
  return http_data;
}

/* Parse response from Topas, a hex string like " 73 0B 00 F1 03 01 00 31 32 ... 0D"
   byte 3: status (0xF1 = ok, 0xFF = error), byte 5-6: first register, byte 7-: values, last 5 bytes: trailer */
bool parseRegister(const String &http_data, uint16_t first_reg, uint16_t count) {
  const uint16_t MAX_BYTES = 500;
  uint8_t buffer[MAX_BYTES];
  uint16_t len = 0;

  // Convert hex string to bytes, ignore whitespace
  uint8_t digits = 0;
  uint8_t current = 0;
  for (unsigned int i = 0; i < http_data.length(); i++) {
    char c = http_data[i];
    if (isspace((unsigned char)c)) {
      continue;
    }
    if (!isxdigit((unsigned char)c)) {
      topas_error = "response is not hex";
      return false;
    }
    uint8_t nibble = (c <= '9') ? c - '0' : (c | 0x20) - 'a' + 10;
    current = (current << 4) | nibble;
    digits++;
    if (digits == 2) {
      if (len >= MAX_BYTES) {
        topas_error = "response too long";
        return false;
      }
      buffer[len++] = current;
      digits = 0;
      current = 0;
    }
  }

  // An error response has no values and is shorter, so check status before length
  if (digits == 0 && len >= 6 && buffer[3] != 0xF1) {
    topas_error = buffer[3] == 0xFF ? "Topas: " + topasErrorToText(buffer[5]) : "unknown status " + String(buffer[3]);
    return false;
  }
  if (digits != 0 || len < 14) {  // header (7) + at least one value (2) + trailer (5)
    topas_error = "response incomplete, " + String(len) + " bytes";
    return false;
  }
  uint16_t reg = buffer[5] | (buffer[6] << 8);
  if (reg != first_reg) {
    topas_error = "got register " + String(reg) + ", expected " + String(first_reg) + ", data:" + http_data.substring(0, 60);
    return false;
  }

  if ((len - 12) / 2 < count) {  // header (7) + trailer (5)
    topas_error = "got " + String((len - 12) / 2) + " registers, expected " + String(count);
    return false;
  }

  for (uint16_t i = 7; i + 1 < len - 5 && count > 0; i += 2) {
    saveRegister(reg, buffer[i] | (buffer[i + 1] << 8));
    reg++;
    count--;
  }
  return true;
}

/* Error codes from Topas own web page */
String topasErrorToText(uint8_t code) {
  switch (code) {
    case 1:
      return "communication error";
    case 2:
      return "insufficient permissions";
    case 3:
      return "value out of range";
    case 4:
      return "busy, previous command is being processed";
  }
  return "unknown error " + String(code);
}

bool saveRegister(uint16_t reg, uint16_t value) {
  //logger.println("REG: " + String(reg) + "=" + String(value));

  for (uint16_t i = 0; i < (sizeof(register_table) / sizeof(register_table[0])); i++) {
    if (register_table[i][0] == reg) {
      // already an entry in table, set new value and ttl
      register_table[i][1] = value;
      register_table[i][2] = DEFAULT_REG_TTL;
      return true;
    }
  }

  for (uint16_t i = 0; i < (sizeof(register_table) / sizeof(register_table[0])); i++) {
    if (register_table[i][0] == 0) {
      // first empty
      register_table[i][0] = reg;
      register_table[i][1] = value;
      register_table[i][2] = DEFAULT_REG_TTL;
      break;
    }
  }
  return true;
}

/* Get value of a saved register, returns false if it hasn't been read */
bool getRegister(uint16_t reg, uint16_t &value) {
  for (uint16_t i = 0; i < (sizeof(register_table) / sizeof(register_table[0])); i++) {
    if (register_table[i][0] == reg) {
      value = register_table[i][1];
      return true;
    }
  }
  return false;
}

/* Scale for water flow: 1, 10, 100 or 1000. Returns false if unknown */
bool getFlowScale(uint16_t &scale) {
  uint16_t exponent = 0;
  if (!getRegister(1027, exponent) || exponent > 3) {
    return false;
  }
  scale = 1;
  while (exponent-- > 0) {
    scale *= 10;
  }
  return true;
}

/* Capacity register is 0 if there is no tank, and 65535 if tank 2 is shared with tank 1 */
bool hasChemicalTank(uint16_t capacity_reg) {
  uint16_t capacity = 0;
  return getRegister(capacity_reg, capacity) && capacity != 0 && capacity != 65535;
}

/* Text is stored with two characters per register, low byte first */
String registersToText(uint16_t first_reg, uint16_t count) {
  String text = "";
  for (uint16_t i = 0; i < count; i++) {
    uint16_t value = 0;
    getRegister(first_reg + i, value);
    if (value & 0xFF) {
      text += (char)(value & 0xFF);
    }
    if (value >> 8) {
      text += (char)(value >> 8);
    }
  }
  return text;
}

String litersToM3(uint32_t liters) {
  return String(liters / 1000.0, 3);
}

void setParsed(struct parsed_register &parsed, const String &data, const String &value) {
  parsed.data = data;
  parsed.value = value;
}

/* Skip values that are missing or out of range */
void setParsedNumber(struct parsed_register &parsed, const String &data, uint16_t value) {
  if (value != 65535) {
    setParsed(parsed, data, String(value));
  }
}

void parseTopasRegiser(uint16_t reg, int16_t value, struct parsed_register list_of_parsed_registers[]) {

  const uint16_t raw = value;  // unsigned value, 65535 = missing or out of range
  uint16_t other = 0;  // value of a related register

  list_of_parsed_registers[0].value = String(value).toInt();
  list_of_parsed_registers[0].data = "";

  // Amount of cleared water day 1-10, two registers per day (low word first), in liters
  if (reg >= 11028 && reg <= 11046 && reg % 2 == 0) {
    uint16_t day = (reg - 11026) / 2;
    uint16_t days = 0;  // number of days in history
    if (getRegister(11026, days) && day <= days && getRegister(reg - 1, other)) {
      setParsed(list_of_parsed_registers[0], "amount_cleared_water_day_" + String(day), litersToM3(((uint32_t)raw << 16) | other));
    }
    return;
  }

  switch (reg) {
    case 1:
      setParsed(list_of_parsed_registers[0], "serial_number", registersToText(1, 4));
      break;

    /* Signals S1-S10, two bits each in 10112 (low word) and 10113. All are off if bit 4 in the status register isn't set */
    case 10000:
      {
        uint32_t signals = 0;
        if (raw & 8) {
          uint16_t high = 0;
          if (!getRegister(10112, other) || !getRegister(10113, high)) {
            break;  // couldn't be read, state is unknown
          }
          signals = ((uint32_t)high << 16) | other;
        }
        for (uint8_t i = 0; i < 10; i++) {
          setParsed(list_of_parsed_registers[i], "signal_s" + String(i + 1), signalToText((signals >> (i * 2)) & 3));
        }
      }
      break;

    /* Settings */
    case 1002:
      setParsedNumber(list_of_parsed_registers[0], "setting_eco_mode_timer", raw);  // in hours
      break;
    case 1018:
      setParsedNumber(list_of_parsed_registers[0], "setting_sedimentation_time", raw);  // in minutes
      break;
    case 1021:
      setParsedNumber(list_of_parsed_registers[0], "setting_max_desalination_time", raw);  // in minutes
      break;
    case 1024:
      setParsedNumber(list_of_parsed_registers[0], "setting_regulation_interval", raw);  // in days
      break;
    case 1025:
      setParsedNumber(list_of_parsed_registers[0], "setting_contamination_factor", raw);  // in percent
      break;
    case 1034:
      setParsedNumber(list_of_parsed_registers[0], "setting_max_drain_time", raw);  // in minutes
      break;
    case 1035:
      setParsedNumber(list_of_parsed_registers[0], "setting_max_overload_time", raw);  // in minutes
      break;
    case 1036:
      setParsedNumber(list_of_parsed_registers[0], "setting_max_denitri_recirculation_time", raw);  // in minutes
      break;
    case 1037:
      setParsedNumber(list_of_parsed_registers[0], "setting_raw_water_pumping_time", raw);  // in minutes
      break;
    case 1044:
      setParsed(list_of_parsed_registers[0], "sand_filter", (raw & 2) ? "1" : "0");
      break;

    /* Chemicals (flockningsmedel), only reported if the tank exists */
    case 1040:
      setParsed(list_of_parsed_registers[0], "chemical_tank_capacity", String(raw / 10.0, 1));  // in liters, 0 = no tank
      break;
    case 1041:
      if (hasChemicalTank(1040)) {
        setParsedNumber(list_of_parsed_registers[0], "chemical_pump_performance", raw);  // in ml/min
      }
      break;
    case 1042:
      if (hasChemicalTank(1040)) {
        setParsedNumber(list_of_parsed_registers[0], "chemical_dose", raw);  // in ml/m3
      }
      break;
    case 1043:
      if (hasChemicalTank(1040)) {
        setParsedNumber(list_of_parsed_registers[0], "chemical_min_process_tank_level", raw);  // in percent between min and max
      }
      break;
    case 1048:
      setParsed(list_of_parsed_registers[0], "chemical_tank_shared", raw == 65535 ? "1" : "0");
      if (raw != 65535) {
        setParsed(list_of_parsed_registers[1], "chemical2_tank_capacity", String(raw / 10.0, 1));  // in liters, 0 = no tank
      }
      break;
    case 11052:
    case 11066:
      if (raw != 65535 && hasChemicalTank(reg == 11052 ? 1040 : 1048)) {
        setParsed(list_of_parsed_registers[0], reg == 11052 ? "chemical_remaining" : "chemical2_remaining", String(raw / 10.0, 1));  // in liters
      }
      break;
    case 11053:
    case 11067:
      if (raw != 65535 && hasChemicalTank(reg == 11053 ? 1040 : 1048)) {
        String name = reg == 11053 ? "chemical_remaining" : "chemical2_remaining";
        setParsed(list_of_parsed_registers[0], name + "_percent", String(raw & 0x7F));
        setParsed(list_of_parsed_registers[1], name + "_days", String(raw >> 7));
      }
      break;

    /* Clock in Topas, 10003 = hour and minute, 10004 = second, 10005 = date */
    case 10005:
      {
        uint16_t second = 0;
        if (getRegister(10003, other) && getRegister(10004, second)) {
          char buffer[32];
          snprintf(buffer, sizeof(buffer), "%04u-%02u-%02u %02u:%02u:%02u", 2000 + (raw >> 9), (raw >> 5) & 0x0F, raw & 0x1F,
            other >> 8, other & 0xFF, second);
          setParsed(list_of_parsed_registers[0], "clock", buffer);
        }
      }
      break;

    case 10058:
      setParsed(list_of_parsed_registers[0], "gsm_signal", String(min((raw & 0xFF) * 100 / 30, 100)));  // in percent
      setParsed(list_of_parsed_registers[1], "gsm_state", gsmStateToText(raw >> 8));
      break;

    case 11051:
      setParsed(list_of_parsed_registers[0], "mode", modeToText(raw));
      break;

    /* Analog inputs */
    case 11054:
    case 11056:
      if (raw != 65535) {
        setParsed(list_of_parsed_registers[0], reg == 11054 ? "input_av1" : "input_av2", String(raw / 100.0, 2));  // in V
      }
      break;
    case 11055:
    case 11057:
      if (raw != 65535) {
        setParsed(list_of_parsed_registers[0], reg == 11055 ? "input_ai1" : "input_ai2", String(raw / 100.0, 2));  // in mA
        if (reg == 11055 && raw >= 400) {  // 4-20 mA sensor, below 4 mA = not connected or below 0 degrees
          setParsed(list_of_parsed_registers[1], "input_ai1_temperature", String((raw - 400) / 16.0, 1));  // in celsius
        }
      }
      break;

    /* Water flow, scale is set by register 1027 */
    case 11058:
      if (raw != 65535 && getFlowScale(other)) {
        setParsed(list_of_parsed_registers[0], "total_cleared_water", String((uint32_t)raw * other));  // in m3
      }
      break;
    case 11065:
      {
        uint16_t flow_meter = 0;
        if (raw != 65535 && getRegister(213, flow_meter) && (flow_meter & 0xFF) && getFlowScale(other)) {
          setParsed(list_of_parsed_registers[0], "total_flow_meter", String((uint32_t)raw * other));  // in m3
        }
      }
      break;
    case 11059:
    case 11060:
    case 11062:
      if (raw != 65535 && getFlowScale(other)) {
        String name = reg == 11059 ? "average_inflow" : reg == 11060 ? "average_inflow_regulation_interval" : "max_daily_inflow";
        setParsed(list_of_parsed_registers[0], name, litersToM3((uint32_t)raw * other));  // in m3
      }
      break;

    case 11000:
      list_of_parsed_registers[0].data = "current_process_tank_level";
      break;
    case 11001:
      list_of_parsed_registers[0].data = "current_ackumulator_tank_level";
      break;
    case 11002:
      list_of_parsed_registers[0].data = "current_capacity";
      list_of_parsed_registers[0].value = String(value / 10).toInt();  // in 10th percent
      break;
    case 11003:
      list_of_parsed_registers[0].data = "current_phase";
      switch(value) {
        case 0:
          list_of_parsed_registers[0].value = "Filling process tank";  // Fyllnings av processtank
          break;
        case 1:
          list_of_parsed_registers[0].value = "Sedimentation";  // Sedimentering
          break;
        case 2:
          list_of_parsed_registers[0].value = "Filling decanter";  // Fyller dekanter
          break;
        case 3:
          list_of_parsed_registers[0].value = "Desalination";  // Avslamning
          break;
        case 4:
          list_of_parsed_registers[0].value = "Draining";  // Tömning av renat vatten
          break;
        case 5:
          list_of_parsed_registers[0].value = "Denitri. fulfillment";  // Denitrifiering fyllning av processtank
          break;
        case 6:
          list_of_parsed_registers[0].value = "Denitri. sedimentation";  // Denitrifiering sedimentering
          break;
        case 7:
          list_of_parsed_registers[0].value = "Denitri- recirculation";  // Denitrifiering recirkulation
          break;
        case 8:
          list_of_parsed_registers[0].value = "Triggering";  // Kör
          break;
      }
      break;

    case 64:
      list_of_parsed_registers[0].data = "Pr1";
      list_of_parsed_registers[0].value = stateToText(value);
      break;
    case 69:
      list_of_parsed_registers[0].data = "Pr2";
      list_of_parsed_registers[0].value = stateToText(value);
      break;
    case 70:
      list_of_parsed_registers[0].data = "Pr3";
      list_of_parsed_registers[0].value = stateToText(value);
      break;
    case 71:
      list_of_parsed_registers[0].data = "Pr4";
      list_of_parsed_registers[0].value = stateToText(value);
      break;
    case 72:
      list_of_parsed_registers[0].data = "Pr5";
      list_of_parsed_registers[0].value = stateToText(value);
      break;

    case 1006:
      list_of_parsed_registers[0].data = "max_process_tank_level";
      break;
    case 1009:
      list_of_parsed_registers[0].data = "max_ackumulator_tank_level";
      break;

    case 10007:
      {
      list_of_parsed_registers[0].data = "dm_kompressordrift";
      if (value & 0b0000000000000001) {
        list_of_parsed_registers[0].value = "1";
      } else {
        list_of_parsed_registers[0].value = "0";
      }

      list_of_parsed_registers[1].data = "pr1";
      if (value & 0b0000000000000010) {
        list_of_parsed_registers[1].value = "1";
      } else {
        list_of_parsed_registers[1].value = "0";
      }

      list_of_parsed_registers[2].data = "v1o_ackumulator_tank";
      if (value & 0b0000000000000100) {
        list_of_parsed_registers[2].value = "1";
      } else {
        list_of_parsed_registers[2].value = "0";
      }

      list_of_parsed_registers[3].data = "v2o_drain_cleaned_water";
      if (value & 0b0000000000001000) {
        list_of_parsed_registers[3].value = "1";
      } else {
        list_of_parsed_registers[3].value = "0";
      }

      list_of_parsed_registers[4].data = "v3o_decanter_filling";
      if (value & 0b0000000000010000) {
        list_of_parsed_registers[4].value = "1";
      } else {
        list_of_parsed_registers[4].value = "0";
      }

      list_of_parsed_registers[5].data = "v4o_desalination";  // avslammning
      if (value & 0b0000000000100000) {
        list_of_parsed_registers[5].value = "1";
      } else {
        list_of_parsed_registers[5].value = "0";
      }

      list_of_parsed_registers[6].data = "pr2_level_ackumulator_tank";  //  Bräddningsnivå i utjämningstank
      if (value & 0b0000000001000000) {
        list_of_parsed_registers[6].value = "1";
      } else {
        list_of_parsed_registers[6].value = "0";
      }

      list_of_parsed_registers[7].data = "pr3_level_ackumulator_tank";   // Bräddningsnivå i utjämningstank
      if (value & 0b000000010000000) {
        list_of_parsed_registers[7].value = "1";
      } else {
        list_of_parsed_registers[7].value = "0";
      }

      list_of_parsed_registers[8].data = "pr4_uv_lamp";
      if (value & 0b000000100000000) {
        list_of_parsed_registers[8].value = "1";
      } else {
        list_of_parsed_registers[8].value = "0";
      }

      list_of_parsed_registers[9].data = "pr5_dosing"; // flockningsmedel
      if (value & 0b0000001000000000) {
        list_of_parsed_registers[9].value = "1";
      } else {
        list_of_parsed_registers[9].value = "0";
      }

      list_of_parsed_registers[10].data = "input_d1";
      if (value & 0b000010000000000) {
        list_of_parsed_registers[10].value = "1";
      } else {
        list_of_parsed_registers[10].value = "0";
      }

      list_of_parsed_registers[11].data = "input_d2";
      if (value & 0b000100000000000) {
        list_of_parsed_registers[11].value = "1";
      } else {
        list_of_parsed_registers[11].value = "0";
      }

      list_of_parsed_registers[12].data = "input_d3";
      if (value & 0b001000000000000) {
        list_of_parsed_registers[12].value = "1";
      } else {
        list_of_parsed_registers[12].value = "0";
      }

      list_of_parsed_registers[13].data = "input_d4";
      if (value & 0b010000000000000) {
        list_of_parsed_registers[13].value = "1";
      } else {
        list_of_parsed_registers[13].value = "0";
      }
      } 
      break;

    case 11004:
      list_of_parsed_registers[0].data = "duration_current_phase";  // in minutes
      break;
    case 11005:
      list_of_parsed_registers[0].data = "duration_fill_process_tank";  // in minutes
      break;
    case 11006:
      list_of_parsed_registers[0].data = "duration_sedimentation";  // in minutes
      break;
    case 11007:
      list_of_parsed_registers[0].data = "duration_decanter_filling";  // in minutes
      break;
    case 11008:
      list_of_parsed_registers[0].data = "duration_desalination";  // in minutes
      break;
    case 11009:
      list_of_parsed_registers[0].data = "duration_drain_clean_water";  // in minutes
      break;
    case 11010:
      list_of_parsed_registers[0].data = "duration_denitrify_fill_process_tank";  // in minutes
      break;
    case 11011:
      list_of_parsed_registers[0].data = "duration_denitri_sedimentation";  // in minutes
      break;
    case 11012:
      list_of_parsed_registers[0].data = "duration_denitri_recirculation";  // in minutes
      break;
    case 11025:
      // 32 bit value in liters, 11024 is the low word
      if (getRegister(11024, other)) {
        setParsed(list_of_parsed_registers[0], "amount_cleared_water_today", litersToM3(((uint32_t)raw << 16) | other));  // in m3
      }
      break;

    case 11047:
      list_of_parsed_registers[0].data = "E107"; // The desludging stage lasts longer than max time (Avslamningsfel processtank)
      if (value & 0b0000000000000001) {
        list_of_parsed_registers[0].value = "1";
      } else {
        list_of_parsed_registers[0].value = "0";
      }
      list_of_parsed_registers[1].data = "E108";  // Emergency water level in bio-reactor (Bräddnivå i processtank)
      if (value & 0b0000000000000010) {
        list_of_parsed_registers[1].value = "1";
      } else {
        list_of_parsed_registers[1].value = "0";
      }

      list_of_parsed_registers[2].data = "E131";  // Dosing container is nearly empty (Flockningsmedel snart slut)
      if (value & 0b0000000000000100) {
        list_of_parsed_registers[2].value = "1";
      } else {
        list_of_parsed_registers[2].value = "0";
      }

      list_of_parsed_registers[3].data = "E133";  // Dosing container 2 is nearlt empty (Flockningsmedel tank 2 snart slut)
      if (value & 0b0000000000001000) {
        list_of_parsed_registers[3].value = "1";
      } else {
        list_of_parsed_registers[3].value = "0";
      }
      break;

    case 11048:
      list_of_parsed_registers[0].data = "E104";
      if (value & 0b0000000000000001) {  // Raw sewage water air-lift pump defect or increased wastewater inflow (Pumpfel råvattenpump)
        list_of_parsed_registers[0].value = "1";
      } else {
        list_of_parsed_registers[0].value = "0";
      }
      list_of_parsed_registers[1].data = "E105";  // Long-term increased level in accumulation tank (Högt inflöde)
      if (value & 0b0000000000000010) {
        list_of_parsed_registers[1].value = "1";
      } else {
        list_of_parsed_registers[1].value = "0";
      }

      list_of_parsed_registers[2].data = "E106";  //  Denitrification stage lasts longer than max time (Avslamningsfel vid denitrifikation)
      if (value & 0b0000000000000100) {
        list_of_parsed_registers[2].value = "1";
      } else {
        list_of_parsed_registers[2].value = "0";
      }

      list_of_parsed_registers[3].data = "E130";  // Dosing container is empty (Flockningsmedel behållare tom)
      if (value & 0b0000000000001000) {
        list_of_parsed_registers[3].value = "1";
      } else {
        list_of_parsed_registers[3].value = "0";
      }

      list_of_parsed_registers[4].data = "E132";  // Dosing continer 2 is empty (Flockningsmedel tank 2 behållare tom)
      if (value & 0b0000000000010000) {
        list_of_parsed_registers[4].value = "1";
      } else {
        list_of_parsed_registers[4].value = "0";
      }

      list_of_parsed_registers[5].data = "E110";  // Air pressure drop in ackumulator tank (Utjämningstank tryckfall)
      if (value & 0b0000000001000000) {
        list_of_parsed_registers[5].value = "1";
      } else {
        list_of_parsed_registers[5].value = "0";
      }

      list_of_parsed_registers[6].data = "E111";  //  Air pressure drop in bio-reactor tank (Processtank tryckfall)
      if (value & 0b0000000010000000) {
        list_of_parsed_registers[6].value = "1";
      } else {
        list_of_parsed_registers[6].value = "0";
      }

      list_of_parsed_registers[7].data = "E150";  // Critical temperature of control unit (Avloppsreningsverket är överhettat)
      if (value & 0b0000000100000000) {
        list_of_parsed_registers[7].value = "1";
      } else {
        list_of_parsed_registers[7].value = "0";
      }
      break;

    case 11049:
      list_of_parsed_registers[0].data = "E101";  // Emergency water level in accumulation tank (Bräddningsnivå i utjämningstank)
      if (value & 0b0000000000000001) {
        list_of_parsed_registers[0].value = "1";
      } else {
        list_of_parsed_registers[0].value = "0";
      }
      list_of_parsed_registers[1].data = "E102";  // Air pressure drop (Tryckfall)
      if (value & 0b0000000000000010) {
        list_of_parsed_registers[1].value = "1";
      } else {
        list_of_parsed_registers[1].value = "0";
      }

      list_of_parsed_registers[2].data = "E103";  // The drainage state lasts longer than max time (Pumpfel renvattenpump)
      if (value & 0b0000000000000100) {
        list_of_parsed_registers[2].value = "1";
      } else {
        list_of_parsed_registers[2].value = "0";
      }

      list_of_parsed_registers[3].data = "E003";  // License not valid (Licensöverträdelse)
      if (value & 0b010000000000000) {
        list_of_parsed_registers[3].value = "1";
      } else {
        list_of_parsed_registers[3].value = "0";
      }
      list_of_parsed_registers[4].data = "E002";  // Electricity power on (Ström återställt)
      if (value & 0b100000000000000) {
        list_of_parsed_registers[4].value = "1";
      } else {
        list_of_parsed_registers[4].value = "0";
      }
      list_of_parsed_registers[5].data = "E001";  // Electricity power off (Strömavbrott)
      if (value & 0b1000000000000000) {
        list_of_parsed_registers[5].value = "1";
      } else {
        list_of_parsed_registers[5].value = "0";
      }
      break;
  }
}

String stateToText(int state) {
  switch(state) {
    case 1:
      return "Manually";
    case 2:
      return "UV-lamp";
    case 3:
      return "Chemicals";  // Flockningsmedel
    case 4:
      return "Backup blower";  // Kompressordrift sekundär kompressor
    case 5:
      return "Emergency ack. level";  // E101 bräddningsnivå i utjämningstank
    case 6:
      return "Prog. timer 1";
    case 7:
      return "Prog. timer 2";
    case 8:
      return "Prog. timer 3";
    case 9:
      return "Interval timer 1";
    case 10:
      return "Interval timer 2";
    case 11:
      return "Float ACU";  // Flyta i utjämningstank
    case 12:
      return "Float in acc. without emergency";  // Float in Acc. without emergency level
    case 13:
      return "Indication of water discharge";
    case 14:
      return "Chemicals 2";  // Flockningsmedel 2
  }
  return "Unknown";
}

String modeToText(uint16_t mode) {
  switch(mode) {
    case 0:
      return "Off";
    case 1:
      return "Automatic";
    case 2:
      return "Manual";
    case 3:
      return "Service";
  }
  return "Unknown";
}

String signalToText(uint8_t signal) {
  switch(signal) {
    case 1:
      return "Warning";  // Varning
    case 2:
      return "Failure";  // Fel
    case 3:
      return "Emergency";  // Haveri
  }
  return "Off";
}

String gsmStateToText(uint16_t state) {
  switch(state) {
    case 1:
      return "Offline";
    case 2:
      return "Online";
    case 3:
      return "Reset";
    case 4:
      return "Recovery";
  }
  return "Unknown";
}
