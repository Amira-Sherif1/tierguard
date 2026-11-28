# config.example.py  -  copy to config.py and fill in the passwords. config.py is in .gitignore.

MQTT_HOST = "p4c64100.ala.eu-central-1.emqxsl.com"   # EMQX Cloud, same as the ESP
MQTT_PORT = 8883
MQTT_USER = "backend"                       # EMQX user for the backend (not the device one)
MQTT_PASS = "BACKEND_PASSWORD"

TELEGRAM_TOKEN = ""                         # from @BotFather; leave "" to use the laptop console only
ALLOWED_CHAT_IDS = []                       # e.g. [123456789]; empty = bot only tells you your id

DEVICE_ID = "tg-01"
METER_TYPE = "prepaid"                      # "prepaid" (card meter) or "postpaid" (monthly bill)
READING_DAY = 1                             # postpaid only: day of month the collector reads the meter
TIMEZONE = "Africa/Cairo"
DB_FILE = "tierguard.db"

# alert thresholds
LOW_CREDIT_DAYS = 3
LOW_CREDIT_EGP = 30
OFFLINE_MIN = 20
NIGHT_START_H, NIGHT_END_H = 1, 5
NIGHT_MIN_EXTRA_W = 250
