#pragma once

// Prozorče sa svim scenama (dugme ▶ gore desno na početnom ekranu); dodir na scenu je pokreće.
namespace scenes_ui {

void build();
void open();
void close();
bool isOpen();
void update();  // iz ui::update(): izmene sa telefona, samo se zatvara posle 30 s bez dodira

}  // namespace scenes_ui
