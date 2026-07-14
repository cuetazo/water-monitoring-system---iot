#include <pgmspace.h>
#define SECRET
#define THINGNAME "iotswtest"
const char WIFI_SSID[] = "your_network";
const char WIFI_PASSWORD[] = "your_password"; 
const char AWS_IOT_ENDPOINT[] = "your_aws_endpoint";
 
// Amazon Root CA 1
static const char AWS_CERT_CA[] PROGMEM = R"EOF(
-----BEGIN CERTIFICATE-----
your amazon certificate
)EOF";
 
// Device Certificate                                               //change this
static const char AWS_CERT_CRT[] PROGMEM = R"KEY(
-----BEGIN CERTIFICATE-----
your device certificate
)KEY";
 
// Device Private Key                                               //change this
static const char AWS_CERT_PRIVATE[] PROGMEM = R"KEY(
-----BEGIN RSA PRIVATE KEY-----
your device private key
-----END RSA PRIVATE KEY-----
)KEY";
