#pragma once

// Sat preko celog ekrana dok se panel ne koristi (umesto ugašenog ekrana).
namespace clock_ui {

void build();
void show();     // posle ui::goHome(); već prikazan = ništa
void hide();     // nazad na početni ekran, samo ako je sat na ekranu
bool ready();    // vreme je poznato (posle NTP sinhronizacije)
bool night();    // noću je svetlo slabije (CLOCK_NIGHT_FROM..CLOCK_NIGHT_TO)
void update();   // iz ui::update()

}  // namespace clock_ui
