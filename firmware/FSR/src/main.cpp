#include <Arduino.h>
#include <AsyncTCP.h>
#include <WiFi.h>
#include <ESPAsyncWebServer.h>

#include "network_credentials.h"

// Configure cores:
static const BaseType_t PRO_CPU = 0;
static const BaseType_t APP_CPU = 1;

// Pin numbers:
// mux
static const int SELECTION_PINS[] = {8, 9, 10, 11};
static const int MUX_OUTPUT_PIN = A0;
static const int NUM_CHANNELS = 16;

// Settings:
static const int NUM_FSRS = 8;
static const int POLL_RATE_HZ = 100;                                               // 100 hz
static const TickType_t POLL_FREQUENCY_TICKS = pdMS_TO_TICKS(1000 / POLL_RATE_HZ); // ticks between polls
static const int POLL_SECONDS_STORED = 5;                                          // store up to 5 seconds of polls
static const int POLL_QUEUE_LEN = POLL_RATE_HZ * POLL_SECONDS_STORED;              // stores 5 seconds of polls at 100 hz
static const int NUM_DENOISING_POLLS = 10;

static const int PRODUCER_THREAD_STACK_SIZE = 2048;
static const int BUFFER_STREAM_SIZE = 1024;
static const int MONITOR_SPEED = 115200;
static const int START_DELAY = 2000;
static const int BLINK_RATE = 250;

// ntp
static const char *NTP_SERVER = GATEWAY_ADDRESS;
static const long GMT_OFFSET_SEC = 0;
static const int DAYLIGHT_OFFSET_SEC = 3600;
static const bool NTP_ENABLED = false;

// network hostname
const char *HOSTNAME = "fsr-alpha";

// server settings:
const int TIMEOUT_TIME = 2000;
const int SERVER_PORT = 80;

// declare server
static AsyncWebServer server(SERVER_PORT);

// Struct declaration
struct dataPoll
{
  long long timestamp;   // timestamp when polls were taken
  int sensorReadings[8]; // values from each fsr
};

// Globals:
static QueueHandle_t pollQueue;

String header; // http request header
unsigned long currentTime = millis();
unsigned long previousTime = 0;

// Utility functions
// extracts the k'th bit from n
int getKBit(int n, int k)
{
  // Serial.println("3");
  int mask = 1 << k;
  int masked_n = n & mask;
  return masked_n >> k;
}

// sets selection pins to tell mux which channel to provide
void setMuxChannel(int channel)
{
  // convert channel number to binary (4-bits)
  // loop through each selection pin, and assign them based on selection bit
  for (int i = 0; i < (sizeof(SELECTION_PINS) / sizeof(int)); i++)
  {
    // Serial.println("2");
    // if the i'th bit of channel is 1:
    if (getKBit(channel, i))
    {
      // set the selection pin to high
      digitalWrite(SELECTION_PINS[i], HIGH);
    }
    else
    {
      // otherwise set the selection pin to low
      digitalWrite(SELECTION_PINS[i], LOW);
    }
  }
}

// gets the analog output of the mux
int getMuxOutput(int channel, int output_pin)
{
  setMuxChannel(channel);
  return analogRead(output_pin);
}

// gets the number of milliseconds since epoch
// returns -1 if something goes wrong
long long getNtpTimestampMs()
{
  if (!NTP_ENABLED)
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

dataPoll getDenoisedDataPoll()
{
  dataPoll denoisedDataPoll;

  // initialize the first set of values
  for (int channel = 0; channel < NUM_FSRS; channel++)
  {
    denoisedDataPoll.sensorReadings[channel] = getMuxOutput(channel, MUX_OUTPUT_PIN);
  }

  // add additional values to allow for getting a very short interval average
  for (int i = 1; i < NUM_DENOISING_POLLS; i++)
  {
    for (int channel = 0; channel < NUM_FSRS; channel++)
    {
      denoisedDataPoll.sensorReadings[channel] += getMuxOutput(channel, MUX_OUTPUT_PIN);
    }
  }

  // divide by the amount of polls to get the average
  for (int channel = 0; channel < NUM_FSRS; channel++)
  {
    denoisedDataPoll.sensorReadings[channel] = denoisedDataPoll.sensorReadings[channel] / NUM_DENOISING_POLLS;
  }

  // set timestamp
  denoisedDataPoll.timestamp = getNtpTimestampMs();

  // output the denoised datapoll
  return denoisedDataPoll;
}

// Tasks:
// Task: every 10 ms, get data from each sensor
// Higher priority (this will always execute when it needs to)
void collectSensorData(void *parameters)
{
  TickType_t collectionLastWakeTime;

  struct dataPoll data; // initializes struct instance for thread

  collectionLastWakeTime = xTaskGetTickCount();
  while (1)
  {
    xTaskDelayUntil(&collectionLastWakeTime, POLL_FREQUENCY_TICKS);

    // collect a denoised data poll
    data = getDenoisedDataPoll();

    // copy it to the queue because it is now ready
    if (xQueueSend(pollQueue, (void *)&data, 0) != pdTRUE)
    {
      // Serial.println("Queue full"); // for now print out debug data to confirm that queue fills up
      digitalWrite(LED_RED, LOW); // rgb led uses low for turning on
    }
    else
    {
      digitalWrite(LED_RED, HIGH);
    }
  }
}

void setup()
{
  // Initialize serial
  Serial.begin(MONITOR_SPEED);

  // set led pin to output
  pinMode(LED_BUILTIN, OUTPUT);
  digitalWrite(LED_BUILTIN, LOW);
  pinMode(LED_RED, OUTPUT);
  digitalWrite(LED_RED, HIGH);
  pinMode(LED_GREEN, OUTPUT);
  digitalWrite(LED_GREEN, HIGH);
  pinMode(LED_BLUE, OUTPUT);
  digitalWrite(LED_BLUE, HIGH);

  // configure selection pins
  for (int i = 0; i < (sizeof(SELECTION_PINS) / sizeof(int)); i++)
  {
    pinMode(SELECTION_PINS[i], OUTPUT);
  }

  // wait to start
  vTaskDelay(pdMS_TO_TICKS(START_DELAY));
  Serial.println();
  Serial.println("--FSR Concurrent Firmware--");

  // create the queue
  pollQueue = xQueueCreate(POLL_QUEUE_LEN, sizeof(struct dataPoll));

  // set up the network connection:
  Serial.print("Connecting to ");
  Serial.println(SSID);
  WiFi.setHostname(HOSTNAME);

  // initiate the connection
  WiFi.begin(SSID, PASSWORD);

  // configure the static ip
  IPAddress ipAddress, gatewayAddress, subnetMask;
  ipAddress.fromString(IP_ADDRESS);
  gatewayAddress.fromString(GATEWAY_ADDRESS);
  subnetMask.fromString(SUBNET_MASK);
  WiFi.config(ipAddress, gatewayAddress, subnetMask);

  // wait for wifi to connect
  Serial.print("Connecting");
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
  Serial.println("Connected!");

  // print connection details
  Serial.print("IP Address: ");
  Serial.println(WiFi.localIP());
  Serial.print("Hostname: ");
  Serial.println(WiFi.getHostname());

  // configure ntp if ntp is enabled
  if (NTP_ENABLED)
  {
    setupTime();
  }

  // configure route for webserver
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request)
            {
              struct dataPoll newData;

              // turns on indicator light while responding
              digitalWrite(LED_BUILTIN, HIGH);

              // creates json object
              AsyncJsonResponse *response = new AsyncJsonResponse();
              JsonObject root = response->getRoot().to<JsonObject>();

              // allows validating correct subsystem is connected / correct firmware
              root["subsystemType"] = "FSR";

              // stores different poll values
              JsonObject dataPolls = root["dataPolls"].to<JsonObject>();

              // creates arrays for each set of poll values
              JsonArray timestamps = dataPolls["timestamps"].to<JsonArray>();
              JsonArray fsr0 = dataPolls["fsr0"].to<JsonArray>();
              JsonArray fsr1 = dataPolls["fsr1"].to<JsonArray>();
              JsonArray fsr2 = dataPolls["fsr2"].to<JsonArray>();
              JsonArray fsr3 = dataPolls["fsr3"].to<JsonArray>();
              JsonArray fsr4 = dataPolls["fsr4"].to<JsonArray>();
              JsonArray fsr5 = dataPolls["fsr5"].to<JsonArray>();
              JsonArray fsr6 = dataPolls["fsr6"].to<JsonArray>();
              JsonArray fsr7 = dataPolls["fsr7"].to<JsonArray>();

              // fill it with data from the queue
              int counter = 0;
              while ((xQueueReceive(pollQueue, (void *)&newData, 0) == pdTRUE) && counter < POLL_QUEUE_LEN)
              { // while an item is successfully received and less than set amount of entries are stored
                // add them to the json arrays
                timestamps.add(newData.timestamp);
                fsr0.add(newData.sensorReadings[0]);
                fsr1.add(newData.sensorReadings[1]);
                fsr2.add(newData.sensorReadings[2]);
                fsr3.add(newData.sensorReadings[3]);
                fsr4.add(newData.sensorReadings[4]);
                fsr5.add(newData.sensorReadings[5]);
                fsr6.add(newData.sensorReadings[6]);
                fsr7.add(newData.sensorReadings[7]);

                counter++;
              }

              // add send timestamp
              root["timeSent"] = getNtpTimestampMs();
              
              // send response
              response->setLength();
              request->send(response);

              // turns off led when done responding
              digitalWrite(LED_BUILTIN, LOW); });

  server.begin(); // start webserver

  // start data collection task
  xTaskCreatePinnedToCore(collectSensorData,
                          "Collect Sensor Data",
                          PRODUCER_THREAD_STACK_SIZE,
                          NULL,
                          2, // priority 2 to make sure it is running on time
                          NULL,
                          PRO_CPU);
}

void loop()
{
  // check if wifi is down
  // if it is then reconnect
  if (WiFi.status() != WL_CONNECTED)
  {
    Serial.println("WIFI DISCONNECTED: RECONNECTING");

    WiFi.disconnect();
    WiFi.reconnect();
    // wait until wifi is reconnected
    Serial.print("WiFi reconnecting");
    while (WiFi.status() != WL_CONNECTED)
    {
      digitalWrite(LED_GREEN, LOW);
      vTaskDelay(pdMS_TO_TICKS(BLINK_RATE));
      digitalWrite(LED_GREEN, HIGH);
      vTaskDelay(pdMS_TO_TICKS(BLINK_RATE));
      Serial.print(".");
    }
    Serial.println();
    Serial.println("WiFi reconnected!");
  }

  // print remaining memory
  Serial.print(">remainingMemory:");
  Serial.println(ESP.getFreeHeap());

  vTaskDelay(pdMS_TO_TICKS(100));
}