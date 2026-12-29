#pragma once

class QApplication;
class QSettings;
class QTranslator;

void configureDesktopApplication(QApplication &app);
void installDesktopLanguage(QApplication &app, const QSettings &settings, QTranslator &translator);
