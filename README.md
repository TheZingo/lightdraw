# LightDraw :black_nib: :wavy_dash:

Interactively draw pattern on decoration objects which are lit up using LED strips (e.g., WS2812B).
It could be used for example for season related objects like Easter eggs, Christmas trees, ...

![Interface Screenshot](https://user-images.githubusercontent.com/4541256/121790042-88e64200-cbdb-11eb-9c65-107cbc9c7a4e.gif)

## Features

- Mouse and Touch support (draw, zoom, move)
- Different pen sizes
- Predefined color palette
- Responsive design
- Runs completely on an ESP32 board

## Usage

1. Flash your ESP32 board: either download a ready-made firmware (see [Prebuilt firmware](#prebuilt-firmware)) or compile and flash it yourself using [PlatformIO](http://platformio.org)
2. Connect the LED strip (use pin 12 as data line for the LED strip or adjust the DATA_PIN define in main.cpp)
3. Power up the EPS32 board
4. It will create a Wi-Fi "LightDraw_xxxxx" (where xxxxx is a board dependent identifier)
5. Connect to the Wi-Fi using password "light_draw"
6. Open the web browser and visit http://192.168.100.1
7. Select your home Wi-Fi and enter the password
8. The board will connect to your home Wi-Fi and will get a new IP address.
9. Connect to the web interface http://xxx.xxx.xxx.xxx (you can get the new IP most likely from your routers web interface)

## Prebuilt firmware

Every release on the [Releases page](https://github.com/TheZingo/lightdraw/releases) has the firmware for a standard ESP32 board (esp32dev, 4 MB flash) attached:

- `lightdraw-esp32dev-merged.bin`: complete image for a first install. Flash it at offset `0x0`, for example right in the browser (Chrome or Edge) with the [ESP web flasher](https://espressif.github.io/esptool-js/), or with `esptool.py --chip esp32 write_flash 0x0 lightdraw-esp32dev-merged.bin`. This also clears saved Wi-Fi, LED layout, color settings, palette and drawing.
- `lightdraw-esp32dev-firmware.bin`: the application only, for updating a board that already runs LightDraw. Flash it at offset `0x10000`; saved settings are kept.

Builds of the latest code (not released yet) can be downloaded from the "Artifacts" section of the runs under [Actions](https://github.com/TheZingo/lightdraw/actions).

## Controls

- **Draw**: drag with the mouse, a finger or a pen over the LEDs to light them in the selected color
- **Colors**: pick one of the six colors on the right; tap the selected color again to change it. The colors are stored on the board, so every browser shows the same palette. The eraser below the colors turns the LEDs you draw over off
- **Zoom**: mouse wheel or trackpad pinch (zooms where the pointer is), two-finger pinch on touch screens, the `-` / `+` buttons or keys
- **Move**: drag with the middle or right mouse button, Space + drag, or two fingers on touch screens
- **Fit to screen**: the fit button, a click on the zoom percentage, or the `0` key
- **Menu**: mirror view, LED numbers, all off, map LEDs, device info

The board remembers the drawing: it is stored a few seconds after the last change and lit again when the board is switched on.

## Color Calibration

Screens and LEDs show the same color values differently: screen colors are gamma encoded (a value of 128 looks about 22% bright), LEDs are linear (128 gives 50% light), and the red, green and blue LEDs differ in strength. The board therefore corrects the colors before sending them to the strip:

- **Gamma** (default 2.2) converts screen values to LED brightness, so mid and dark colors are no longer washed out
- **White balance** scales red, green and blue so white looks white (default 255/176/240, FastLED's typical LED strip)
- **Brightness** and **Max current** dim all LEDs; the current limit protects the power supply (USB gives up to 500 mA)

Open **Color calibration** in the menu, choose a test pattern (white, gray steps, colors or your drawing) and move the sliders while looking at the tree; changes show immediately. **Save** stores the values on the board. LEDs only emit light, so dark colors such as brown or olive will always look like dim orange or yellow.

## Wiring

![Wiring for Light Draw](docs/LightDraw_Wiring.png)

## Customize Model

The project is not yet optimized to easily customize the model, but if you are willing to adapt a JavaScript class you can proceed as follows:

The model is defined in a JavaScript class `LEDModel` which is located in the file _html\interface.html_.
It provides three methods:

- `getDimensions()`
- `getLEDs()`
- `drawModel(context)`

### Define Figure

The object is drawn to a HTML5 canvas element using JavaScript. Drawing is implemented in the `drawModel(context)` method, which gets a drawing context ([CanvasRenderingContext2D](https://developer.mozilla.org/en-US/docs/Web/API/CanvasRenderingContext2D)).
You can find the basics on how to draw 2D elements in the following tutorial: [Mozilla Developer Network Canvas Tutorial](https://developer.mozilla.org/en-US/docs/Web/API/Canvas_API/Tutorial).

`getDimensions()` shall return the height and width of the bounding box for the drawing, e.g. `return { height: 500, width: 300 };`

### Define LEDs

The LEDs are defined on top of the drawing by specifying their ID (starting with 0) and the coordinates on the canvas.
`getLEDs()` has to return an array of all LEDs with id, (x,y) coordinates and initial color as hex value (should be #000000), e.g.

```javascript
 return [
     {x: 150, y: 70, id:0, color: '#000000'},
     {x: 173, y: 75, id:25, color: '#000000'},
     {x: 208, y: 93, id:24, color: '#000000'},
     [...]
     ];
```

The current model is a Christmas tree (pole with four branches). By default its LEDs are spread evenly along `wirePath`, the route of the LED string starting at LED 0.

### Map the LEDs

To place the LEDs where they really are, open the menu and choose **Map LEDs**. The board lights one LED at a time in white; tap where it is in the drawing and the next one lights up. Your drawing comes back when mapping ends. **Skip** keeps an LED where it is (e.g. one you cannot see), **Back** goes to the previous one, **Save** stores the positions on the board so every browser uses them, and **Reset** goes back to the default layout.

## Testing the Interface Locally

`tools/mock_server.py` imitates the board (web page, `/status`, `/settings`, `/led` and the `/ws` WebSocket) and prints every LED change. It only needs Python 3:

```
python tools/mock_server.py
```

Then open http://localhost:8080. The page is read on every request, so edits to _html\interface.html_ show up after a reload. Use `--host 0.0.0.0` to test from a phone on the same network.

## Contributions and Development

The project uses [PlatformIO](http://platformio.org) an open-source ecosystem for IoT development.
If you'd like to contribute, please fork the repository and use a feature branch. Pull requests are warmly welcome.

## License

[MIT](https://choosealicense.com/licenses/mit/)
