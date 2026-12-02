# PARK / 10 - Aplicación Móvil para Android 14+ (API 34) e IoT

Aplicación de control de estacionamiento por código QR desarrollada en **HTML5, CSS3, JavaScript y Kotlin**, lista para compilar en **Android Studio** para **Android 14 en adelante (API 34/35)**.

---

## Funciones Reales Implementadas

### 1. Lector de Cámara QR Real y Decodificación de Fotos (`qr-scanner.js`):
- **Cámara física:** Accede a la cámara trasera real del dispositivo mediante `navigator.mediaDevices.getUserMedia` con autofoco.
- **Doble motor de decodificación:** 
  1. API nativa de Android 14 `BarcodeDetector` (Acelerado por hardware en Chromium).
  2. Motor integrado `jsQR` (100% offline, analiza frames de video o imágenes sin necesidad de conexión a internet).
- **Decodificación de fotos de la galería:** Permite subir o tomar fotos de un ticket arrugado o impreso; el motor extrae los píxeles reales y decodifica el QR.
- **Entrada manual de tickets:** Si la cámara física está dañada, el usuario puede teclear su número de ticket (ej. `#ET-00042`) para consultar directamente su estado.
- **Linterna / Flash:** Soporta encendido y apagado de flash en hardware compatible vía `CameraManager` nativo y restricciones HTML5.
- **Respuesta háptica:** Vibración del dispositivo (`navigator.vibrate` / `VibratorManager` en Android) al detectar un ticket válido.

### 2. Generador de Códigos QR en Vivo (`qrcode.bundle.js`):
- Genera códigos QR reales y escaneables en tiempo real sobre elementos `<canvas>` tanto en **"Tu ticket"** como en **"Ticket pagado"**.
- El código generado en la pantalla de salida contiene los datos validados (`PARK10:#ET-00042:PAID:...`) para que los sensores de la pluma/barrera de salida lo lean desde la pantalla del teléfono.

### 3. Motor IoT y Persistencia Real (`iot-service.js`):
- **Cálculo de tiempo y tarifa en vivo:** Calcula el tiempo transcurrido exacto con base en la hora de entrada (`Date.now() - entryTime`). Tarifa: $20.00/hr con redondeo por fracción.
- **Tolerancia real de 20 minutos:** Al pagar el ticket, registra la hora exacta de cobro y activa una cuenta regresiva de **20 minutos persistente** contra el reloj del sistema (no se reinicia al cerrar la app).
- **Control de cajones IoT:** Mantiene el estado de ocupación de los 10 cajones en almacenamiento local persistente y cuenta con interfaz para conectar sensores de ultrasonido/ESP32 vía REST HTTP (`syncSpotWithBackend`).

### 4. Proyecto Nativo para Android 14+ (`android/`):
- **Configuración de Gradle:**
  - `compileSdk = 34` (Android 14 UpsideDownCake)
  - `targetSdk = 34`
  - `minSdk = 26` (Android 8.0+)
  - Gradle Wrapper 8.5 integrado.
- **Permisos de Android 14 (`AndroidManifest.xml`):**
  - `android.permission.CAMERA`
  - `android.permission.VIBRATE`
  - `android.permission.INTERNET`
  - `android.permission.POST_NOTIFICATIONS` (Requerido en Android 13/14+)
- **MainActivity en Kotlin (`MainActivity.kt`):**
  - **Edge-to-Edge nativo:** Barra de estado y navegación adaptadas al diseño moderno con `WindowInsetsControllerCompat`.
  - **Selector de archivos nativo:** Implementa `WebChromeClient.onShowFileChooser` para que `<input type="file">` abra el selector de fotos y cámara nativo de Android 14.
  - **Notificaciones locales nativas:** Envía una notificación al sistema Android al confirmar el pago indicando los 20 minutos de tolerancia y la hora límite.
  - **Auto-concesión de cámara en WebView:** Intercepta `WebChromeClient.onPermissionRequest` para conceder la cámara al escáner sin pantallas intermedias.
  - **JavaScriptInterface (`AndroidBridge`):** Puente de comunicación bidireccional entre la interfaz web y las APIs nativas de Android (vibración, linterna, toasts, notificaciones).
  - **Assets integrados:** Los archivos web se empaquetan en `app/src/main/assets/` para funcionar sin internet (100% offline).

---

## Estructura del Proyecto Organizada por Apps

El proyecto está organizado de forma modular, separando las aplicaciones y sus respectivos proyectos nativos de Android:

```
c:\Users\sdk\Music\iot app\
├── cliente-app/                # APP CLIENTE (Estacionamiento IoT / Escáner de Tickets)
│   ├── index.html              # Interfaz móvil del cliente (Inicio, QR y Estatus)
│   ├── styles.css              # Estilos responsivos Edge-to-Edge
│   ├── app.js                  # Controlador de la aplicación del cliente
│   ├── qr-scanner.js           # Escáner de QR con cámara real y fotos (jsQR)
│   ├── iot-service.js          # Control de cajones, tarifas y puente Android
│   ├── firebase-service.js     # Sincronización en la nube (Realtime Database)
│   ├── qrcode.bundle.js        # Generador offline de QR
│   ├── jsqr.bundle.js          # Decodificador de imágenes y frames
│   └── android/                # Proyecto nativo de Android Studio (com.park10.iot)
│       └── app/src/main/...
│
├── totem-app/                  # APP TÓTEM (Kiosko Expendedor / Impresora Térmica)
│   ├── index.html              # Interfaz kiosko del Tótem
│   ├── styles.css              # Estilos de pantalla para kiosko / punto de acceso
│   ├── totem.js                # Lógica de emisión y generación de tickets
│   ├── escpos-printer.js       # Driver de impresión térmica ESC/POS por Bluetooth
│   ├── firebase-totem.js       # Sincronización de tickets del kiosko con Firebase
│   ├── qrcode.bundle.js        # Generador offline de QR para tickets
│   ├── totem_screen.png        # Captura de pantalla de la app Tótem
│   └── android/                # Proyecto nativo de Android Studio (com.park10.totem)
│       └── app/src/main/...
│
├── instalar_app.bat            # Menú interactivo para compilar e instalar APKs por ADB
├── package.json                # Scripts npm para ejecutar y sincronizar assets
└── iot_parking_expansion_plan.md # Plan de arquitectura y expansión del sistema
```

---

## Cómo Ejecutar y Probar

### Conexión de PARK 10 con Firebase

La app Cliente, el Tótem, el ESP32 y el dashboard comparten el proyecto `park10-iot-31384`. El firmware y el panel usan **Realtime Database**. Las reglas de Cloud Firestore se administran por separado.

- [Consola de Realtime Database](https://console.firebase.google.com/project/park10-iot-31384/database/park10-iot-31384-default-rtdb/data)
- [URL base de la base de datos](https://park10-iot-31384-default-rtdb.firebaseio.com)
- [Configuración de la app web en Firebase](https://console.firebase.google.com/project/park10-iot-31384/settings/general)

| Ruta REST | Uso |
| --- | --- |
| `/parking/spots.json` | Cajones `01` a `10`. El ESP32 publica el booleano `sensor` y el operador puede asignar un estado `manual`. |
| `/parking/status/latido.json` | Marca de tiempo del último latido del ESP32. |
| `/parking/status/plumillas.json` | Estado de las plumillas reportado por el ESP32. |
| `/parking/stats.json` | Fecha y contador de entradas del ESP32. |
| `/parking/commands.json` | Órdenes del panel y respuestas del ESP32. |
| `/parking/tickets/{id}.json` | Ticket generado por el ESP32 al aceptar una entrada mediante el botón físico. |
| `/parking/print_jobs/{id}.json` | Cola de tickets para la app Cliente Android. Cada orden solo puede ser tomada una vez. |

**ESP32.** Abre `esp32/estacionamiento/estacionamiento.ino` en Arduino IDE. En `esp32/estacionamiento/firebase-secrets.h` escribe el SSID y la contraseña de una red Wi‑Fi de 2.4 GHz con acceso a Internet. Ese archivo contiene la cuenta del dispositivo y está excluido de Git. Si trabajas en una copia nueva, usa `firebase-secrets.example.h` como plantilla y asigna a la cuenta el rol `esp32` en `/parking_access/{uid}`. El monitor serie usa 115200 baudios. Con el ESP32 conectado a Firebase, el latido, los diez sensores y las plumillas se publican juntos cada segundo.

El multiplexor mixto lleva su pin común a GPIO26. Usa C4–C13 para los diez cajones, C14 para presencia en entrada y C15 para presencia en salida. Los IR se leen en digital y detectan un vehículo con nivel bajo. La LCD I²C de 16×2 usa SDA en GPIO21 y SCL en GPIO4. El firmware detecta su dirección al arrancar.

Para habilitar el cierre automático de entrada, el detector debe cubrir la zona de movimiento de la pluma y entregar nivel bajo al detectar y nivel alto al liberar. Puedes configurarlo en `firebase-secrets.h` de dos formas.

- Si conservas C14 antes de la pluma, conecta el detector de paso a un GPIO independiente y define `PARK10_PIN_PASO_ENTRADA` con ese GPIO. Los GPIO sin resistencia interna requieren polarización externa compatible con 3.3 V.
- Si C14 está en la zona de paso donde se detiene el auto para pedir su ticket, define `PARK10_C14_EN_ZONA_DE_PASO 1` y conserva el cable en C14. Cuando C14 detecta el auto, la LCD pide pulsar el botón. El botón emite el ticket y abre la pluma. La pluma baja cuando el auto deja libre C14 durante al menos 900 ms.

Si la pluma se abre con la zona libre, espera a que el detector registre el paso antes de cerrar. Permanece abierta si el detector sigue ocupado o si el cierre automático está sin configurar. La salida conserva su temporizador.

**Dashboard.** Ejecuta `python -m http.server 8082 --bind 127.0.0.1 --directory dashboard` desde la raíz. Abre [el panel local](http://127.0.0.1:8082), pulsa **Continuar con Google** y elige la cuenta de operador configurada en Firebase. Realtime Database requiere una sesión de Google con correo verificado y permiso de operador.

**App Cliente Android.** En **Inicio**, pulsa **Continuar con Google** para ver los cajones desde Firebase. La app indica cuándo el ESP32 dejó de reportar. Al escanear un ticket impreso, consulta su folio, cajón y hora de entrada. La consulta es de lectura y el pago todavía es local. Se registró la huella SHA-1 de la clave debug de este equipo. Si compilas con otra clave de firma, registra su huella en la app correspondiente de Firebase.

**Impresión desde la app Cliente.** Inicia sesión con la cuenta Google del operador. Empareja una impresora térmica Bluetooth clásica compatible con ESC/POS desde los ajustes de Android. En **Ajustes** de la app, busca la impresora, selecciónala, configura el papel de 58 u 80 mm, el encabezado, el pie y el corte según tu equipo. Activa la impresión automática, guarda y haz una impresión de prueba. Deja la app abierta y pulsa el botón físico de entrada. Si el ESP32 acepta la entrada, publica el ticket y la app lo manda a la impresora. El Tótem ya no participa en este flujo.

**Salida desde la app Cliente.** La cámara se abre al entrar en **QR**. Después de escanear un ticket real, pulsa **Solicitar salida** en **Estatus**. El operador verifica el pago o permiso y pulsa **Autorizar** en el dashboard. El conductor tiene dos minutos para pulsar **Abrir pluma de salida** desde la app. Firebase consume ese permiso al enviar la orden. Para cerrar sesión, ve a **Ajustes → Cuenta**.

Si la impresora falla antes del envío, la orden sigue pendiente. Si se interrumpe el envío, comprueba el papel o el estado de la orden en Firebase antes de imprimir otra copia. Las órdenes publicadas quedan en Firebase mientras el teléfono está cerrado. Las entradas pendientes de subir desde un ESP32 sin Internet se conservan en memoria hasta que recupere la red o se reinicie.

### Opción 1: En tu Navegador Web

- **App Cliente:**
  ```bash
  npm run start:cliente
  # Disponible en: http://localhost:8080
  ```
- **App Tótem:**
  ```bash
  npm run start:totem
  # Disponible en: http://localhost:8081
  ```

### Opción 2: Instalador Automático en Dispositivos Android (ADB)
Ejecuta el script incluido en la raíz del proyecto:
```cmd
instalar_app.bat
```
El instalador te permitirá:
1. Sincronizar archivos y compilar/instalar la **App Tótem**.
2. Sincronizar archivos y compilar/instalar la **App Cliente**.
3. Compilar e instalar **ambas aplicaciones** a la vez.

### Opción 3: En Android Studio
- Para la **App Cliente**, abre en Android Studio la carpeta: `c:\Users\sdk\Music\iot app\cliente-app\android`.
- Para la **App Tótem**, abre en Android Studio la carpeta: `c:\Users\sdk\Music\iot app\totem-app\android`.
- Para sincronizar cambios del frontend a los assets de Android:
  ```bash
  npm run sync:cliente   # Para la App Cliente
  npm run sync:totem     # Para la App Tótem
  npm run sync:all       # Para ambas
  ```
