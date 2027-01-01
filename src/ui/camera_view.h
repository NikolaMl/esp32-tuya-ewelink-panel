#pragma once
#include <Arduino.h>

// Kamere na ekranu:
//   - jedna preko celog ekrana (dodir na oznaku na slici kuće, pločicu u listi ili malu sliku ispod).
//     Dodir prikazuje / krije traku sa nazivom, HD/SD i strelicama.
//   - sve odjednom: stranica levo od početnog ekrana.
// Oba prikaza se zatvaraju sama posle 2 min bez dodira.
namespace camera_ui {

void build();
bool available();             // ima bar jedna uključena kamera
void open(const String& id);  // jedna kamera, cameras::Camera::id
void openAll();               // stranica sa svim kamerama
void close();                 // zatvori jednu kameru (nazad odakle je otvorena)
void closeAll();              // zatvori sve prikaze kamera (pa početni ekran)
void update();                // iz ui::update()
bool wantsAwake();            // ekran se ne gasi dok je kamera otvorena

}  // namespace camera_ui
