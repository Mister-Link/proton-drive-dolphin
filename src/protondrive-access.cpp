// protondrive-access: the "Allow Changes" dialog for Proton Drive in Dolphin.
//
// Proton Drive is read only by default. This dialog is the only thing that grants write access:
//   unlocked-until  adding allowed (upload new files, create folders, copy)
//   full-until      also deleting, moving, renaming and replacing
// both in ~/.config/kio-protondrive/, as Unix times, for at most one hour.
// There are deliberately no command-line options: access is granted only by clicking.
//
// SPDX-License-Identifier: GPL-2.0-or-later

#include <QApplication>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QIcon>
#include <QLabel>
#include <QHBoxLayout>
#include <QPushButton>
#include <QRadioButton>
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

    QDialog dlg;
    dlg.setWindowTitle(u"Allow Changes"_s);
    auto *layout = new QVBoxLayout(&dlg);
    layout->setSpacing(10);

    auto *title = new QLabel(u"Allow Changes to Proton Drive"_s);
    QFont tf = title->font();
    tf.setPointSizeF(tf.pointSizeF() * 1.25);
    tf.setBold(true);
    title->setFont(tf);
    layout->addWidget(title);

    const auto subtext = [](const QString &text, int indent) {
        auto *l = new QLabel(text);
        l->setWordWrap(true);
        l->setEnabled(false); // dimmed, like KDE's secondary text
        l->setContentsMargins(indent, 0, 0, 0);
        return l;
    };

    auto *row = new QHBoxLayout;
    row->addWidget(new QLabel(u"Duration:"_s));
    auto *duration = new QComboBox;
    for (const auto &[minutes, label] : {std::pair{5, u"5 minutes"_s}, {15, u"15 minutes"_s}, {30, u"30 minutes"_s}, {60, u"1 hour"_s}}) {
        duration->addItem(label, minutes);
    }
    duration->setCurrentIndex(1);
    row->addWidget(duration);
    row->addStretch();
    layout->addLayout(row);
    layout->addWidget(subtext(u"Returns to read-only afterwards."_s, 0));
    layout->addSpacing(4);

    const int radioIndent = 24;
    auto *addOnly = new QRadioButton(u"Add only"_s);
    addOnly->setChecked(true);
    layout->addWidget(addOnly);
    layout->addWidget(subtext(u"Add new files and folders."_s, radioIndent));
    auto *full = new QRadioButton(u"Full access"_s);
    layout->addWidget(full);
    layout->addWidget(subtext(u"Add, rename, replace, move, and delete files and folders."_s, radioIndent));

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(u"Allow Changes"_s);
    buttons->button(QDialogButtonBox::Cancel)->setDefault(true);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);

    // Only while changes are allowed: a way back to read-only, and what's allowed until when.
    constexpr int kReturnedToReadOnly = 3;
    if (now < addUntil) {
        auto *back = buttons->addButton(u"Return to Read-Only"_s, QDialogButtonBox::ResetRole);
        QObject::connect(back, &QPushButton::clicked, &dlg, [&dlg] {
            dlg.done(kReturnedToReadOnly);
        });
        const bool isFull = now < fullUntil;
        layout->addSpacing(4);
        layout->addWidget(subtext(u"Currently: %1 until %2."_s.arg(isFull ? u"Full access"_s : u"Add only"_s,
                                                                   hhmm(isFull ? fullUntil : addUntil)),
                                  0));
    }
    layout->addSpacing(6);
    layout->addWidget(buttons);
    dlg.setMinimumWidth(400);

    const int result = dlg.exec();
    if (result == kReturnedToReadOnly) {
        const bool ok = writeEpoch(u"full-until"_s, 0) && writeEpoch(u"unlocked-until"_s, 0);
        return ok ? kReturnedToReadOnly : 2;
    }
    if (result != QDialog::Accepted) {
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
