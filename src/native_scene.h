/* The scene the native-UI bring-up build shows: tesserae-native/scenes/home.json,
 * compacted. A paired device will be sent its scene; this one is built in so the
 * build needs no network. */
#pragma once

static const char NATIVE_SCENE_JSON[] =
    "{\"scene\":0,\"theme\":\"dark\",\"pages\":[{\"id\":\"home\",\"root\":{\"type\":\"grid\",\"cols\":4,\"rows\":2,\"childre"
    "n\":[{\"type\":\"clock\",\"span\":[2,1],\"label\":\"Home\",\"icon\":\"house\",\"caption_bind\":\"greeting\"},{\"type"
    "\":\"value\",\"label\":\"Living room\",\"icon\":\"thermometer-simple\",\"bind\":\"living_temp\",\"unit\":\"°C\",\"pr"
    "ecision\":1,\"caption_bind\":\"living_note\",\"history\":\"living_history\"},{\"type\":\"gauge\",\"label\":\"Hum"
    "idity\",\"icon\":\"drop\",\"bind\":\"humidity\",\"unit\":\"%\"},{\"type\":\"toggle\",\"label\":\"Floor lamp\",\"icon\":"
    "\"lightbulb\",\"bind\":\"lamp\",\"action\":\"lamp.toggle\"},{\"type\":\"toggle\",\"label\":\"Front door\",\"icon\":\""
    "lock\",\"bind\":\"door\",\"action\":\"door.toggle\",\"on\":\"Locked\",\"off\":\"Unlocked\"},{\"type\":\"list\",\"span\""
    ":[2,1],\"label\":\"Today\",\"icon\":\"calendar\",\"bind\":\"agenda\",\"max\":3}]}},{\"id\":\"energy\",\"root\":{\"typ"
    "e\":\"grid\",\"cols\":3,\"rows\":2,\"children\":[{\"type\":\"chart\",\"span\":[2,2],\"label\":\"Power\",\"icon\":\"lig"
    "htning\",\"bind\":\"power\",\"unit\":\"W\",\"history\":\"power_history\"},{\"type\":\"value\",\"label\":\"Today\",\"ic"
    "on\":\"chart-line\",\"bind\":\"energy_today\",\"unit\":\"kWh\",\"precision\":1},{\"type\":\"button\",\"label\":\"All"
    " off\",\"icon\":\"power\",\"action\":\"scene.all_off\"}]}}],\"data\":{\"greeting\":\"Good morning\",\"living_tem"
    "p\":21.4,\"living_note\":\"Feels like 20°\",\"living_history\":[19.8,19.6,19.5,19.9,20.4,20.9,21.2,21.1"
    ",21.3,21.6,21.5,21.4],\"humidity\":46,\"lamp\":true,\"door\":true,\"agenda\":[{\"text\":\"Stand-up\",\"detail"
    "\":\"09:30\",\"icon\":\"users\"},{\"text\":\"Parcel arrives\",\"detail\":\"13:00–15:00\",\"icon\":\"package\"},{\"te"
    "xt\":\"Dinner with Sam\",\"detail\":\"19:00\",\"icon\":\"heart\"}],\"power\":412,\"power_history\":[310,295,300"
    ",420,890,1240,760,540,480,455,430,412],\"energy_today\":6.3}}";
