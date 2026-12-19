# Smart LPG Monitor — Web Application

This local educational prototype connects to the ESP32's Firebase Realtime Database and shows weight, gas level, consumption, experimental MQ-2 readings, events and refill estimates. It also runs without hardware or internet using clearly labeled synthetic data.

## 1. Run the project (Windows)

1. Extract the ZIP.
2. Open the `LPG_Smart_Monitor_Web` folder in VS Code.
3. Open Terminal → New Terminal.
4. Run:

   ```powershell
   python app.py
   ```

5. Open http://127.0.0.1:5000 in your browser.

Python 3.9 or newer is required. There is **no pip install, no Flask, no TensorFlow, no virtual environment and no external package**. If `python` is not recognized, try `py -3 app.py`. You can also double-click `start.bat` if Windows permits batch files. To stop: Ctrl+C. If port 5000 is already in use, run `python app.py --port 5001` and open http://127.0.0.1:5001.

## 2. Demonstrate the project now (even with faulty HX711)

Select **Demo mode**. Each reading is simulated and updates every 5 seconds.

- Normal — normal weight and gas level.
- Low gas — approximately 15% remaining, refill reminder.
- Critical gas — approximately 5% remaining, urgent refill.
- Gas warning — simulated high MQ-2 ADC response.
- Sensor fault — invalid weight, no ML forecast.

No demo button changes Firebase, commands an ESP32, drives a physical buzzer or releases gas.
The app logs demo scenarios and data locally. The Telegram test button sends a manually requested, clearly labeled test message after configuration.

## 3. Live Firebase data

Open `config.json` in a text editor. The previously provided Firebase Web API key and database URL are already included. Enter the **same email/password used in your ESP32 sketch** and keep the device ID unchanged:

```json
{
  "firebase_email": "your-device-email@example.com",
  "firebase_password": "your-firebase-password",
  "device_id": "lpg01"
}
```

Edit only those fields in the existing full JSON file; keep the other fields and valid comma syntax. Do not paste the JavaScript firebaseConfig object or the Firebase UID into device_id.

Use the same cylinder settings as the INO code: the current demo defaults are empty 2 kg and full gas capacity 5 kg.

Keep Firebase Authentication → Sign-in method → Email/Password enabled and the device user created.

**Optional history import:** Your existing secure rules allow live reads. To import the most recent 250 history entries and 250 events, open Realtime Database → Rules, publish the contents of `firebase_rules.json`. These rules preserve the user-scoped access and add timestamp indexes; integrate the index additions rather than replacing unrelated rules if the database contains other projects. The app polls latest about every 10 seconds, and imports indexed history/events about every two minutes. No data is written back by the web application.

Restart `app.py` and select **Live sensors**. The app signs in through Firebase REST and automatically gets the UID, using:

```text
devices/<authenticated UID>/lpg01/latest
devices/<authenticated UID>/lpg01/history
devices/<authenticated UID>/lpg01/events
```

A previous ESP32 log of **Firebase READING HTTP: 204** indicates that Firebase accepted the write. **HX711 ERROR** means the hardware weight is not available. The dashboard correctly shows missing weight/refill metrics instead of inventing values. A stale or disconnected device is not treated as safe. The latest reading becomes stale after 45 seconds.

## 4. Telegram test

1. Open your bot and send /start.
2. Enter the existing bot token and chat ID in `config.json`.
3. Restart `app.py`.
4. Click **Send Telegram test** in the dashboard. The message is labeled TEST / DEMONSTRATION even if a warning scenario is selected.

The Telegram API must be reachable. The app verifies the API response before showing a confirmation. Keep your token and credentials private. The ESP32 is responsible for its existing automatic live alerts; the web app does not duplicate them. The web app only sends a message when you click the manual test button.

## 5. Data storage

- Firebase continues receiving ESP32 latest/history/events via your existing firmware.
- The web app creates `data/monitor.sqlite3` automatically. It caches distinct live readings/events and stores demo readings and local test events separately.
- Each mode has separate recent records, event logs and a CSV export. Open the CSV in Excel.
- Live records are scoped by the Firebase database, account and device ID.
- `demo_dataset.csv` is the bundled synthetic training dataset; real measurements are not required for Demo mode.
- Database files are intentionally generated at runtime, not included in the ZIP. Simulated readings are recorded while the server is running.

## 6. Machine learning method and limitations

The model uses **ordinary least-squares linear regression**, fitting remaining gas (kg) against elapsed days. The negative slope estimates consumption in kg/day.

- Estimated days until refill = max(0, current remaining gas − 20% capacity) / daily consumption rate.
- Demo trains only on the bundled synthetic dataset and uses the current simulated remaining gas.
- Live trains on the latest actual consumption cycle using the most recent valid measurement of each UTC day. It requires at least 3 daily samples over 2 days, a declining trend, and recent valid calibrated weight. It resets the training cycle after a noticeable weight increase (possible refill).
- R² is fit on the training samples, not a test-set accuracy percentage. It is not evidence of the accuracy of a real LPG forecast.
- ML results are estimates and do not automatically purchase or book an LPG refill.
- Historical data is locally retained, but the Firebase import is bounded to the newest 250 records each time. Neither local history nor Telegram delivery is a safety guarantee.

## 7. Project files

```text
LPG_Smart_Monitor_Web/
  app.py                 # HTTP server, Firebase, SQLite, Telegram and regression
  config.json            # Fill credentials locally
  config.example.json    # Blank-secret template
  firebase_rules.json    # Optional Firebase history/event indexes
  demo_dataset.csv       # Synthetic demo training dataset
  start.bat              # Optional Windows launcher
  static/
    index.html
    style.css
    app.js
  data/                  # Created automatically when run
```

The app binds to localhost only and never serves config.json or the database. It uses Python's normal HTTPS certificate validation. Do not publish config.json with your actual credentials or expose this local educational server to the Internet.

### Safety and hardware

Use ordinary inert demonstration weights. A 20 kg load cell is not suitable for weighing a typical full domestic LPG cylinder. Do not deliberately release LPG for testing; MQ-2 raw ADC is not a validated gas concentration or a certified gas leak alarm. The local application cannot make hardware-safe decisions. The previous HX711 and MQ-2 zero readings require troubleshooting, not a software-generated weight.

