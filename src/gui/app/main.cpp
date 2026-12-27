#include <QApplication>
#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QLibraryInfo>
#include <QLocale>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTranslator>
#include <QtGlobal>
#include <string>
#include <string_view>

#include "common/utils/string_utils.h"

#include "mainwindow.h"
#include "utils/im_env.h"

namespace {

QStringList TranslationSearchPaths() {
  // Prefer XDG_DATA_DIRS (if set), then fall back to standard locations,
  // finally app-relative share.
  QStringList paths;
  const QByteArray xdg = qgetenv("XDG_DATA_DIRS");
  if (!xdg.isEmpty()) {
    const std::string xdg_str = xdg.toStdString();
    for (const std::string_view part : vinput::str::Split(xdg_str, ':')) {
      if (!part.empty()) {
        paths.push_back(QString::fromStdString(std::string(part)));
      }
    }
  }
  const QStringList std = QStandardPaths::standardLocations(QStandardPaths::GenericDataLocation);
  for (const auto& p : std) {
    if (!paths.contains(p)) {
      paths.push_back(p);
    }
  }
  paths.push_back(QCoreApplication::applicationDirPath() + "/../share");
  paths.push_back(QCoreApplication::applicationDirPath());
  return paths;
}

bool TryLoadCandidatesFromRoot(QTranslator& translator, const QString& root,
                               const QStringList& candidates) {
  for (const auto& name : candidates) {
    // System path pattern
    QString path = QDir(root).filePath("vinput/translations/" + name + ".qm");
    if (translator.load(path)) {
      return true;
    }
    // Local path pattern (for running directly from build dir)
    path = QDir(root).filePath(name + ".qm");
    if (translator.load(path)) {
      return true;
    }
  }
  return false;
}

bool TryLoadTranslation(QTranslator& translator) {
  const QString locale = QLocale::system().name();
  const QStringList candidates = {
      locale,
      locale.left(2),
  };
  for (const auto& root : TranslationSearchPaths()) {
    if (TryLoadCandidatesFromRoot(translator, root, candidates)) {
      return true;
    }
  }
  return false;
}

} // namespace

int main(int argc, char* argv[]) {
  vinput::gui::ApplyImEnvironment(argc, argv);

  // Defer widget styling to the active Qt platform theme and system palette.
  QApplication::setDesktopSettingsAware(true);
  const QApplication app(argc, argv);

  QTranslator translator;
  if (TryLoadTranslation(translator)) {
    QCoreApplication::installTranslator(&translator);
  }

  // Qt's own translations (qtbase_*) cover standard dialog buttons such as
  // OK/Cancel in QDialogButtonBox.
  QTranslator qtTranslator;
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
  const QString qt_translations_path = QLibraryInfo::path(QLibraryInfo::TranslationsPath);
#else
  const QString qt_translations_path = QLibraryInfo::location(QLibraryInfo::TranslationsPath);
#endif
  if (qtTranslator.load(QLocale::system(), QStringLiteral("qtbase"), QStringLiteral("_"),
                        qt_translations_path)) {
    QCoreApplication::installTranslator(&qtTranslator);
  }

  MainWindow window;
  window.resize(840, 600);
  window.show();

  return QApplication::exec();
}
