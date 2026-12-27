#include "pages/hotwords/hotword_page.h"

#include <QFile>
#include <QFileDevice>
#include <QFileDialog>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QIODevice>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QString>
#include <QTextEdit>
#include <QTextStream>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>
#include <variant>

#include "common/config/core_config_types.h"

#include "gui/utils/config_manager.h"

namespace vinput::gui {

namespace {

QString FirstLocalHotwordsPath(const CoreConfig& config) {
  for (const auto& prov : config.asr.providers) {
    if (const auto* local = std::get_if<LocalAsrProvider>(&prov)) {
      return QString::fromStdString(local->hotwordsFile);
    }
  }
  return {};
}

} // namespace

HotwordPage::HotwordPage(QWidget* parent)
    : QWidget(parent), editFile_(new QLineEdit()), textContent_(new QTextEdit()),
      btnBrowse_(new QPushButton(tr("Browse..."))) {
  auto* layout = new QVBoxLayout(this);

  auto* fileLayout = new QHBoxLayout();
  editFile_->setPlaceholderText(tr("Path to hotwords file..."));
  fileLayout->addWidget(editFile_);
  fileLayout->addWidget(btnBrowse_);
  layout->addLayout(fileLayout);

  auto* lblWords =
      new QLabel(tr("Hotwords (one per line, optional transducer score: \"word:2.0\"):"));
  layout->addWidget(lblWords);

  layout->addWidget(textContent_);

  connect(btnBrowse_, &QPushButton::clicked, this, &HotwordPage::onBrowseClicked);
  connect(editFile_, &QLineEdit::editingFinished, this,
          [this]() { loadContent(editFile_->text().trimmed()); });
  connect(&ConfigManager::Get(), &ConfigManager::hotwordsChanged, this,
          &HotwordPage::onConfigHotwordsChanged);

  QTimer::singleShot(0, this, &HotwordPage::reload);
}

void HotwordPage::loadContent(const QString& path) {
  if (path.isEmpty()) {
    load_failed_ = false;
    textContent_->clear();
    return;
  }
  const QFileInfo info(path);
  if (!info.exists()) {
    // Allow specifying a new path that will be created on Save.
    load_failed_ = false;
    return;
  }
  QFile f(path);
  if (info.isFile() && f.open(QIODevice::ReadOnly | QIODevice::Text)) {
    QTextStream stream(&f);
    const QString text = stream.readAll();
    if (f.error() == QFileDevice::NoError && stream.status() == QTextStream::Ok) {
      textContent_->setPlainText(text);
      load_failed_ = false;
      return;
    }
  }
  load_failed_ = true;
  QMessageBox::warning(this, tr("Error"), tr("Failed to read hotwords file: %1").arg(path));
}

void HotwordPage::onConfigHotwordsChanged() {
  const QString path = FirstLocalHotwordsPath(ConfigManager::Get().Load());
  if (path != last_config_path_) {
    reload();
  }
}

void HotwordPage::reload() {
  const QString path = FirstLocalHotwordsPath(ConfigManager::Get().Load());
  last_config_path_ = path;
  editFile_->setText(path);
  loadContent(path);
}

QString HotwordPage::hotwordsFilePath() const {
  return editFile_->text().trimmed();
}

QString HotwordPage::hotwordsContent() const {
  return textContent_->toPlainText();
}

bool HotwordPage::hasLoadError() const {
  return load_failed_;
}

void HotwordPage::onBrowseClicked() {
  const QString fileName = QFileDialog::getOpenFileName(this, tr("Select Hotwords File"), "",
                                                        tr("Text Files (*.txt);;All Files (*)"));
  if (fileName.isEmpty()) {
    return;
  }
  editFile_->setText(fileName);
  loadContent(fileName);
}

} // namespace vinput::gui
