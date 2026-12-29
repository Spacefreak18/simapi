#Custom Serial

## Intro
Most custom LED devices or even purchased LED devices are some combination of an Arduino or ESP32 and WS2182 or similar LED strips.

To allow for a wide range of different behaviors, we use a common sketch for all of these devices. Then with that common sketch we can use custom lua to control the LEDs allowing for any behavior under the sun.

The sketch can be downloaded [here](https://www.simhubdash.com/official/ProMicroStandard/ProMicroSimhubStandardLedDriver_v1.1.zip). It implements the same original protocol as simhub.

You must upload the sketch to your target device with something like Arduino Studio IDE.

## Sketch Setup
Once uploaded there will be some customizations to make in the main setup code. Open the and find the code that looks like this and edit it to match the the physical characteristics of your device.

```
//-------------------------
// ------- General sketch informations
//-------------------------
// This sketch is delivered as simple SimHub compatible arduino pro micro leds driver. 
// See joined documentation for details about using it.

//-------------------------
// ------- Upload protection settings
//-------------------------
// Set to 1 to enable upload protection, upload from arduino IDE will be disabled after the specified delay (UPLOAD_AVAILABLE_DELAY),
// This can be unlocked using one of the following ways :
// - by unplugging/plugging back the arduino, upload will be enabled for the defined time.
// - by sending the magic string on the serial port : (0xFF)(0xFF)(0xFF)(0xFF)(0xFF)(0xFF)unloc
#define ENABLE_UPLOAD_PROTECTION 1
// Delay (in ms) after the arduino startup (plug/unplug/reset) where the upload will be available, after this delay upload will be locked.
#define UPLOAD_AVAILABLE_DELAY 15000

//-------------------------
// ------- LED STRIP X Settings
//-------------------------
// How many leds on this strip? Set to 0 to disable.
#define STRIP1_RGBLEDCOUNT 39
// Data pin
#define STRIP1_DATAPIN 6
// 0 left to right, 1 right to left
#define STRIP1_RIGHTTOLEFT 0
// Strip type (NEOPIXEL = WS2812B compatible, PL9823 = PL9823)
#define STRIP1_TYPE NEOPIXEL
```

## LUA Creation

Before creating your own custom lua, I recommend using one of the community contributed lua files available in the [repository](https://github.com/Spacefreak18/monocoque/tree/master/conf).

One you have the device pointing to the target lua in your configuration ( scroll down to the configuration section ), you can then test the behavior using the default built in monocoque test sequence with ```monocoque test```.

In the future I will have a link to another readme of all the data and functions that are available in the lua files. It is constantly growing, and also easy to add to so pull requests are welcome.

## Configuration
Add this to your monocoque.config swapping the config for your lua file and the devpath with your target device.

```
configs = (
            {         
                sim = "default";         
                car = "default";         
                devices = (         
                    {   device       = "Serial";
                        type         = "Simleds";
                        config       = "~/git/monocoque/conf/rpms_and_radar.lua"
                        baud         = 115200;
                        devpath      = "/dev/ttyACM0";
                    } );
            } );
```
