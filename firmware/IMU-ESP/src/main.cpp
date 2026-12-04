// BLE Boilerplate comes from NimBLE_Client Demo by: H2zero

#include <Arduino.h>
#include <AsyncTCP.h>
#include <NimBLEDevice.h>
#include <WiFi.h>
#include <ESPAsyncWebServer.h>
#include <DataPoll.h>

#include "network_credentials.h"

// Constants
// bluetooth
const char *IMU_SERVICE_UUID = "88fc1bd0-8154-454a-b2bd-fe4cc329d1d5";
const char *IMU_CHARACTERISTIC_UUID = "547af7ac-aa68-47eb-a0df-d827e39615bf";
const NimBLEUUID IMU_SERVICE(IMU_SERVICE_UUID);
const NimBLEUUID IMU_CHARACTERISTIC(IMU_CHARACTERISTIC_UUID);

// web server
const char *HOSTNAME = "imu-alpha";
const int BLINK_RATE = 500;
const int POLL_QUEUE_LEN = 1000;
const int SERVER_PORT = 80;

// ntp
const char *NTP_SERVER = GATEWAY_ADDRESS;
const long GMT_OFFSET_SEC = 0;
const int DAYLIGHT_OFFSET_SEC = 3600;
const bool ENABLE_NTP = false;

// synchronization
const int MUTEX_TIMEOUT = 5000; // ms

// Globals
static const NimBLEAdvertisedDevice *advDevice;
static bool doConnect = false;
static uint32_t scanTimeMs = 5000; /** scan time in milliseconds, 0 = scan forever */

// mutex and value for tracking peripheral connect time
static SemaphoreHandle_t lastConnectTimeMsMutex;
static int64_t lastConnectTimeMs = 0; // the last time that the peripheral was connected

// queue for storing DataPolls
static QueueHandle_t pollQueue;

// used for managing webserver
AsyncWebServer server(SERVER_PORT);

// gets the number of milliseconds since epoch
// returns -1 if something goes wrong
long long getNtpTimestampMs()
{
  if (!ENABLE_NTP)
  {
    return millis();
  }

  long long ntpTimestampMs;

  struct timeval tv;
  if (gettimeofday(&tv, NULL) != 0)
  {
    Serial.println("FAILED to obtain time");
    return -1;
  }

  ntpTimestampMs = tv.tv_sec * 1e3;   // make room for ms
  ntpTimestampMs += tv.tv_usec / 1e3; // add ms / cut the microsecond part
  return ntpTimestampMs;
}

// calculates acceleration value in g's from raw acceleration value
// normally is implemented on board w/ IMU, but calculation is done later
// to allow for easy BLE transmission
float calcAccel(int16_t rawAccel) {
  int defaultAccelRange = 16;
  float accelG = (float)rawAccel * 0.061 * (defaultAccelRange >> 1) / 1000;
  return accelG;
}

/** Define a class to handle the callbacks when scan events are received */
class ScanCallbacks : public NimBLEScanCallbacks
{
  void onResult(const NimBLEAdvertisedDevice *advertisedDevice) override
  {
    Serial.printf("Advertised Device found: %s\n", advertisedDevice->toString().c_str());
    if (advertisedDevice->isAdvertisingService(IMU_SERVICE))
    {
      Serial.printf("Found Our Service\n");
      /** stop scan before connecting */
      NimBLEDevice::getScan()->stop();
      /** Save the device reference in a global for the client to use*/
      advDevice = advertisedDevice;
      /** Ready to connect now */
      doConnect = true;
    }
  }

  /** Callback to process the results of the completed scan or restart it */
  void onScanEnd(const NimBLEScanResults &results, int reason) override
  {
    Serial.printf("Scan Ended, reason: %d, device count: %d; Restarting scan\n", reason, results.getCount());
    NimBLEDevice::getScan()->start(scanTimeMs, false, true);
  }
} scanCallbacks;

/** Notification / Indication receiving handler callback */
void notifyCB(NimBLERemoteCharacteristic *pRemoteCharacteristic, uint8_t *pData, size_t length, bool isNotify)
{
  std::string str = (isNotify == true) ? "Notification" : "Indication";
  str += " from ";
  str += pRemoteCharacteristic->getClient()->getPeerAddress().toString();
  str += ": Service = " + pRemoteCharacteristic->getRemoteService()->getUUID().toString();
  str += ", Characteristic = " + pRemoteCharacteristic->getUUID().toString();
  str += ", Value = " + std::string((char *)pData, length);
  Serial.printf("%s\n", str.c_str());

  // Decode pData and plot the decoded data
  Serial.printf("RX BYTES LENGTH: %d\n", length);

  // if the right amount of bytes were sent then decode the message
  // otherwise print an error message
  if (length == sizeof(DataPoll))
  {
    // Decode bytes in pData
    DataPoll incomingDataPoll(pData);

    // Swaps out timestamp w/ timestamp on the ESP
    incomingDataPoll.data.timestamp = getNtpTimestampMs();

    // Updates the last connect time
    xSemaphoreTake(lastConnectTimeMsMutex, MUTEX_TIMEOUT);
    lastConnectTimeMs = incomingDataPoll.data.timestamp;
    xSemaphoreGive(lastConnectTimeMsMutex);

    Serial.println();
    Serial.printf(">timestamp: %d|t\n", incomingDataPoll.data.timestamp);
    Serial.printf(">accelX: %f\n", calcAccel(incomingDataPoll.data.accelX));
    Serial.printf(">accelY: %f\n", calcAccel(incomingDataPoll.data.accelY));
    Serial.printf(">accelZ: %f\n", calcAccel(incomingDataPoll.data.accelZ));
    Serial.printf(">batteryAdc: %d|t\n", incomingDataPoll.data.batteryAdc);

    // send object to the queue for being shared with the webserver
    if (xQueueSend(pollQueue, (void *)&incomingDataPoll, 0) != pdTRUE)
    {
      // if the queue is full then turn on the red led
      digitalWrite(LED_RED, LOW);
    }
    else
    {
      // otherwise turn it off
      digitalWrite(LED_RED, HIGH);
    }
  }
  else
  {
    Serial.printf("ERROR: Incorrect number of bytes in notification (expected: %d; actual: %d)", sizeof(DataPoll), length);
  }
}

/** Handles the provisioning of clients and connects / interfaces with the server */
bool connectToServer()
{
  NimBLEClient *pClient = nullptr;

  /** Check if we have a client we should reuse first **/
  if (NimBLEDevice::getCreatedClientCount())
  {
    /**
     *  Special case when we already know this device, we send false as the
     *  second argument in connect() to prevent refreshing the service database.
     *  This saves considerable time and power.
     */
    pClient = NimBLEDevice::getClientByPeerAddress(advDevice->getAddress());
    if (pClient)
    {
      if (!pClient->connect(advDevice, false))
      {
        Serial.printf("Reconnect failed\n");
        return false;
      }
      Serial.printf("Reconnected client\n");
    }
    else
    {
      /**
       *  We don't already have a client that knows this device,
       *  check for a client that is disconnected that we can use.
       */
      pClient = NimBLEDevice::getDisconnectedClient();
    }
  }

  /** No client to reuse? Create a new one. */
  if (!pClient)
  {
    if (NimBLEDevice::getCreatedClientCount() >= MYNEWT_VAL(BLE_MAX_CONNECTIONS))
    {
      Serial.printf("Max clients reached - no more connections available\n");
      return false;
    }

    pClient = NimBLEDevice::createClient();

    Serial.printf("New client created\n");

    /**
     *  Set initial connection parameters:
     *  These settings are safe for 3 clients to connect reliably, can go faster if you have less
     *  connections. Timeout should be a multiple of the interval, minimum is 100ms.
     *  Min interval: 12 * 1.25ms = 15, Max interval: 12 * 1.25ms = 15, 0 latency, 150 * 10ms = 1500ms timeout
     */
    pClient->setConnectionParams(12, 12, 0, 150);

    /** Set how long we are willing to wait for the connection to complete (milliseconds), default is 30000. */
    pClient->setConnectTimeout(5 * 1000);

    if (!pClient->connect(advDevice))
    {
      /** Created a client but failed to connect, don't need to keep it as it has no data */
      NimBLEDevice::deleteClient(pClient);
      Serial.printf("Failed to connect, deleted client\n");
      return false;
    }
  }

  if (!pClient->isConnected())
  {
    if (!pClient->connect(advDevice))
    {
      Serial.printf("Failed to connect\n");
      return false;
    }
  }

  Serial.printf("Connected to: %s RSSI: %d\n", pClient->getPeerAddress().toString().c_str(), pClient->getRssi());

  /** Now we can read/write/subscribe the characteristics of the services we are interested in */
  NimBLERemoteService *pSvc = nullptr;
  NimBLERemoteCharacteristic *pChr = nullptr;
  NimBLERemoteDescriptor *pDsc = nullptr;

  pSvc = pClient->getService(IMU_SERVICE_UUID);
  if (pSvc)
  {
    pChr = pSvc->getCharacteristic(IMU_CHARACTERISTIC_UUID);
    if (pChr)
    {
      if (pChr->canNotify())
      {
        if (!pChr->subscribe(true, notifyCB))
        {
          pClient->disconnect();
          return false;
        }
      }
      else if (pChr->canIndicate())
      {
        /** Send false as first argument to subscribe to indications instead of notifications */
        if (!pChr->subscribe(false, notifyCB))
        {
          pClient->disconnect();
          return false;
        }
      }
    }
  }
  else
  {
    Serial.printf("%s service not found.\n", IMU_SERVICE_UUID);
  }

  Serial.printf("Done with this device!\n");
  return true;
}

// configures to use time from ntp server
void setupTime()
{
  // turn on led while setup isnt yet done correctly
  // if it doesnt turn off then something is wrong
  digitalWrite(LED_BLUE, LOW);
  configTime(GMT_OFFSET_SEC, DAYLIGHT_OFFSET_SEC, NTP_SERVER);

  // test that time is configured
  struct tm tinfo;
  if (getLocalTime(&tinfo))
  {
    digitalWrite(LED_BLUE, HIGH);
  }
}

void setup()
{
  Serial.begin(115200);

  // set led pin to output
  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, LOW);
  pinMode(LED_RED, OUTPUT);
  digitalWrite(LED_RED, HIGH);
  pinMode(LED_GREEN, OUTPUT);
  digitalWrite(LED_GREEN, HIGH);
  pinMode(LED_BLUE, OUTPUT);
  digitalWrite(LED_BLUE, HIGH);

  Serial.printf("Starting NimBLE Client\n");

  // Create queues and mutexes
  pollQueue = xQueueCreate(POLL_QUEUE_LEN, sizeof(DataPoll));
  lastConnectTimeMsMutex = xSemaphoreCreateMutex();

  /** Initialize NimBLE and set the device name */
  NimBLEDevice::init("NimBLE-Client");

  /** Optional: set the transmit power */
  NimBLEDevice::setPower(3); /** 3dbm */
  NimBLEScan *pScan = NimBLEDevice::getScan();

  /** Set the callbacks to call when scan events occur, no duplicates */
  pScan->setScanCallbacks(&scanCallbacks, false);

  /** Set scan interval (how often) and window (how long) in milliseconds */
  pScan->setInterval(100);
  pScan->setWindow(100);

  /**
   * Active scan will gather scan response data from advertisers
   *  but will use more energy from both devices
   */
  pScan->setActiveScan(true);

  /** Start scanning for advertisers */
  pScan->start(scanTimeMs);
  Serial.printf("Scanning for peripherals\n");

  // Configure wifi
  Serial.println("Wifi Setup");
  Serial.print("Connecting to ");
  Serial.println(SSID);
  WiFi.setHostname(HOSTNAME);
  WiFi.begin(SSID, PASSWORD);

  // configure static ip
  IPAddress ipAddress, gatewayAddress, subnetMask;
  ipAddress.fromString(IP_ADDRESS);
  gatewayAddress.fromString(GATEWAY_ADDRESS);
  subnetMask.fromString(SUBNET_MASK);
  WiFi.config(ipAddress, gatewayAddress, subnetMask);

  // wait for wifi to connect
  while (WiFi.status() != WL_CONNECTED)
  {
    // blinky and print .
    digitalWrite(LED_GREEN, LOW);
    vTaskDelay(pdMS_TO_TICKS(BLINK_RATE));
    digitalWrite(LED_GREEN, HIGH);
    vTaskDelay(pdMS_TO_TICKS(BLINK_RATE));
    Serial.print(".");
  }

  // print connection details
  Serial.println("");
  Serial.println("WiFi connected.");
  Serial.print("IP Address: ");
  Serial.println(WiFi.localIP());
  Serial.print("Hostname: ");
  Serial.println(WiFi.getHostname());

  // configure ntp if ntp enabled
  if (ENABLE_NTP)
  {
    setupTime();
  }

  // set up webserver
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request)
            {
              struct DataPoll currDataPoll(0, 0, 0, 0, 0);

              // turns on indicator light while responding
              digitalWrite(LED_BUILTIN, HIGH);

              // creates json object
              AsyncJsonResponse *response = new AsyncJsonResponse();
              JsonObject root = response->getRoot().to<JsonObject>();

              // allows validating correct subsystem is connected / correct firmware
              root["subsystemType"] = "IMU";

              // stores different poll values
              JsonObject dataPolls = root["dataPolls"].to<JsonObject>();

              // creates arrays for each set of poll values
              JsonArray timestamps = dataPolls["timestamps"].to<JsonArray>();
              JsonArray accelX = dataPolls["accelX"].to<JsonArray>();
              JsonArray accelY = dataPolls["accelY"].to<JsonArray>();
              JsonArray accelZ = dataPolls["accelZ"].to<JsonArray>();
              JsonArray batteryAdc = dataPolls["batteryAdc"].to<JsonArray>(); 
            
              // fill it with data from the queue
              int counter = 0;
              while ((xQueueReceive(pollQueue, (void *)&currDataPoll, 0) == pdTRUE) && counter < POLL_QUEUE_LEN)
              { // while an item is successfully received and less than set amount of entries are stored
                // add them to the json arrays
                timestamps.add(currDataPoll.data.timestamp);
                accelX.add(calcAccel(currDataPoll.data.accelX));
                accelY.add(calcAccel(currDataPoll.data.accelY));
                accelZ.add(calcAccel(currDataPoll.data.accelZ));
                batteryAdc.add(currDataPoll.data.batteryAdc);

                counter++;
              }

              // turn off queue full led (prevents it being stuck on while imu sleeps)
              digitalWrite(LED_RED, HIGH);

              // add peripheral information
              xSemaphoreTake(lastConnectTimeMsMutex, MUTEX_TIMEOUT);
              root["lastConnectTimeMs"] = lastConnectTimeMs;
              xSemaphoreGive(lastConnectTimeMsMutex);

              // TODO: either remove or add functionality to this placeholder
              root["signalStrengthDbm"] = 0;

              // add send timestamp
              root["timeSent"] = getNtpTimestampMs();
              
              // send response
              response->setLength();
              request->send(response);

              // turns off led when done responding
              digitalWrite(LED_BUILTIN, LOW); });

  server.begin(); // start webserver
}

void loop()
{
  // check if wifi is down
  // if it is then reconnect
  if (WiFi.status() != WL_CONNECTED)
  {
    Serial.print("WIFI DISCONNECTED: RECONNECTING");
    WiFi.disconnect();
    WiFi.reconnect();
    // wait until wifi is reconnected
    while (WiFi.status() != WL_CONNECTED)
    {
      // blinky and print .
      digitalWrite(LED_GREEN, LOW);
      vTaskDelay(pdMS_TO_TICKS(BLINK_RATE));
      digitalWrite(LED_GREEN, HIGH);
      vTaskDelay(pdMS_TO_TICKS(BLINK_RATE));
      Serial.print(".");
    }
    Serial.println();
    Serial.println("WiFi reconnected");
  }

  // manage bluetooth:
  if (doConnect)
  {
    doConnect = false;
    /** Found a device we want to connect to, do it now */
    if (connectToServer())
    {
      Serial.printf("Success! we should now be getting notifications, scanning for more!\n");
    }
    else
    {
      Serial.printf("Failed to connect, starting scan\n");
    }

    NimBLEDevice::getScan()->start(scanTimeMs, false, true);
  }
}