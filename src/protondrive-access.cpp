// protondrive-access: the "Enable Writing" dialog for Proton Drive in Dolphin.
//
// Proton Drive is read only by default. This dialog is the only thing that grants write access:
//   unlocked-until  adding allowed (upload new files, create folders, copy)
//   full-until      also deleting, moving, renaming and replacing
// both in ~/.config/kio-protondrive/, as Unix times, for at most one hour.
// There are deliberately no command-line options: access is granted only by clicking.
//
// SPDX-License-Identifier: GPL-2.0-or-later

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFormLayout>
#include <QIcon>
#include <QLabel>
#include <QPushButton>
#include <QSaveFile>
#include <QStandardPaths>
#include <QVBoxLayout>

using namespace Qt::StringLiterals;

namespace
{
QString configDir()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation) + u"/kio-protondrive"_s;
}

qint64 readEpoch(const QString &name)
{
    QFile f(configDir() + u"/"_s + name);
    if (!f.open(QIODevice::ReadOnly)) {
        return 0;
    }
    return QString::fromUtf8(f.readAll()).trimmed().toLongLong();
}

bool writeEpoch(const QString &name, qint64 t)
{
    QDir().mkpath(configDir());
    QSaveFile f(configDir() + u"/"_s + name);
    if (!f.open(QIODevice::WriteOnly)) {
        return false;
    }
    f.write(QByteArray::number(t));
    return f.commit();
}

QString hhmm(qint64 t)
{
    return QDateTime::fromSecsSinceEpoch(t).toString(u"HH:mm"_s);
}
} // namespace

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(u"protondrive-access"_s);
    QApplication::setApplicationDisplayName(u"Proton Drive"_s);
    QApplication::setDesktopFileName(u"org.kde.dolphin"_s);
    QApplication::setWindowIcon(QIcon::fromTheme(u"folder-cloud"_s));

    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const qint64 addUntil = readEpoch(u"unlocked-until"_s);
    const qint64 fullUntil = std::min(readEpoch(u"full-until"_s), addUntil);
    QString current = u"Right now Proton Drive is read only."_s;
    if (now < fullUntil) {
        current = u"Right now: full access until %1."_s.arg(hhmm(fullUntil));
    } else if (now < addUntil) {
        current = u"Right now: adding only, until %1."_s.arg(hhmm(addUntil));
    }

    QDialog dlg;
    dlg.setWindowTitle(u"Enable Writing to Proton Drive"_s);
    auto *layout = new QVBoxLayout(&dlg);

    auto *intro = new QLabel(u"<b>Allow changes to your Proton Drive for a while.</b><br>"
                             u"Afterwards it goes back to read only by itself."_s);
    intro->setWordWrap(true);
    layout->addWidget(intro);

    auto *form = new QFormLayout;
    auto *duration = new QComboBox;
    for (const auto &[minutes, label] : {std::pair{5, u"5 minutes"_s}, {15, u"15 minutes"_s}, {30, u"30 minutes"_s}, {60, u"1 hour"_s}}) {
        duration->addItem(label, minutes);
    }
    duration->setCurrentIndex(1);
    form->addRow(u"Allow for:"_s, duration);
    layout->addLayout(form);

    auto *full = new QCheckBox(u"Also allow deleting, moving, renaming and replacing files"_s);
    full->setChecked(false);
    layout->addWidget(full);

    auto *explain = new QLabel;
    explain->setWordWrap(true);
    explain->setContentsMargins(24, 0, 0, 0);
    layout->addWidget(explain);
    const auto updateExplain = [&] {
        explain->setText(full->isChecked()
                             ? u"⚠ Full access: anything in your Drive can be changed, moved to trash or deleted from trash."_s
                             : u"Adding only: upload new files, create folders and copy. Nothing already in your Drive "
                               u"can be deleted, moved, renamed or replaced."_s);
    };
    updateExplain();
    QObject::connect(full, &QCheckBox::toggled, &dlg, updateExplain);

    auto *currentLabel = new QLabel(u"<i>%1</i>"_s.arg(current));
    layout->addSpacing(6);
    layout->addWidget(currentLabel);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(u"Enable Writing"_s);
    buttons->button(QDialogButtonBox::Ok)->setIcon(QIcon::fromTheme(u"document-edit"_s));
    buttons->button(QDialogButtonBox::Cancel)->setDefault(true);
    buttons->button(QDialogButtonBox::Cancel)->setFocus();
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    layout->addWidget(buttons);
    dlg.setMinimumWidth(440);

    if (dlg.exec() != QDialog::Accepted) {
        return 1;
    }
    const int minutes = std::clamp(duration->currentData().toInt(), 1, 60);
    const qint64 until = QDateTime::currentSecsSinceEpoch() + qint64(minutes) * 60;
    // Full first off, then the add grant, then full on: never briefly more access than chosen.
    bool ok = writeEpoch(u"full-until"_s, 0);
    ok = ok && writeEpoch(u"unlocked-until"_s, until);
    if (full->isChecked()) {
        ok = ok && writeEpoch(u"full-until"_s, until);
    }
    return ok ? 0 : 2;
}
