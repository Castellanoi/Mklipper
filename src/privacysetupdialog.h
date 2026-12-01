/*
    SPDX-FileCopyrightText: 2026 Mklipper contributors
    SPDX-License-Identifier: GPL-2.0-or-later
*/
#pragma once

#include <QDialog>
#include <QList>

class HoverTooltipController;
class QCheckBox;
class QLabel;
class QPushButton;

class PrivacySetupDialog : public QDialog
{
    Q_OBJECT

public:
    explicit PrivacySetupDialog(QWidget *parent = nullptr);

    void refreshTheme();

    bool autoCheckUpdatesChecked() const;
    bool allowInAppInstallChecked() const;
    void setAutoCheckUpdatesChecked(bool checked);
    void setAllowInAppInstallChecked(bool checked);

    void applyAndSave();

Q_SIGNALS:
    void showPrivacyPolicyRequested();

protected:
    void done(int r) override;

private:
    QLabel *m_logoLabel = nullptr;
    QLabel *m_subtitleLabel = nullptr;
    QList<QLabel *> m_descLabels;
    QLabel *m_footerNoteIcon = nullptr;
    QLabel *m_footerNoteLabel = nullptr;
    QCheckBox *m_autoCheckUpdates = nullptr;
    QCheckBox *m_allowInAppInstall = nullptr;
    QPushButton *m_policyBtn = nullptr;
    QPushButton *m_saveBtn = nullptr;
    HoverTooltipController *m_tooltipController = nullptr;
    bool m_saved = false;
};
