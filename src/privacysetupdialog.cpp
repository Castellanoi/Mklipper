/*
    SPDX-FileCopyrightText: 2026 Mklipper contributors
    SPDX-License-Identifier: GPL-2.0-or-later
*/
#include "privacysetupdialog.h"

#include "flaticons.h"
#include "hovertooltip.h"
#include "settings.h"
#include "themestyle.h"

#include <QApplication>
#include <QCheckBox>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QVBoxLayout>

PrivacySetupDialog::PrivacySetupDialog(QWidget *parent)
    : QDialog(parent)
{
    setWindowTitle(tr("Privacidad y actualizaciones — Mklipper"));
    setMinimumWidth(560);

    auto *s = MklipperSettings::self();
    auto *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(18, 18, 18, 16);
    mainLayout->setSpacing(12);

    // Header
    auto *headerLayout = new QHBoxLayout;
    headerLayout->setSpacing(12);

    m_logoLabel = new QLabel(this);
    m_logoLabel->setFixedSize(40, 40);
    headerLayout->addWidget(m_logoLabel, 0, Qt::AlignTop);

    auto *headerText = new QVBoxLayout;
    headerText->setSpacing(3);

    auto *titleLabel = new QLabel(tr("Elige tus preferencias de privacidad y actualizaciones"), this);
    QFont titleFont = titleLabel->font();
    titleFont.setBold(true);
    titleFont.setPointSizeF(titleFont.pointSizeF() + 1.8);
    titleLabel->setFont(titleFont);
    titleLabel->setWordWrap(true);

    m_subtitleLabel = new QLabel(
        tr("Mklipper funciona 100 % de forma local y sin telemetría. Antes de continuar, indica si deseas activar estas dos funciones opcionales:"),
        this);
    m_subtitleLabel->setWordWrap(true);
    QFont subFont = m_subtitleLabel->font();
    subFont.setPointSizeF(qMax(8.6, subFont.pointSizeF() - 0.6));
    m_subtitleLabel->setFont(subFont);

    headerText->addWidget(titleLabel);
    headerText->addWidget(m_subtitleLabel);
    headerLayout->addLayout(headerText, 1);
    mainLayout->addLayout(headerLayout);

    auto addOptionCard = [this, mainLayout](const QString &checkboxTitle,
                                            bool initialChecked,
                                            const QString &explanation,
                                            QCheckBox **outCheck) {
        auto *card = new QFrame(this);
        card->setObjectName(QStringLiteral("mklipperCard"));
        auto *cardLayout = new QVBoxLayout(card);
        cardLayout->setContentsMargins(14, 12, 14, 12);
        cardLayout->setSpacing(6);

        auto *cb = new QCheckBox(checkboxTitle, card);
        cb->setChecked(initialChecked);
        QFont cbFont = cb->font();
        cbFont.setBold(true);
        cb->setFont(cbFont);
        cardLayout->addWidget(cb);

        auto *desc = new QLabel(explanation, card);
        desc->setWordWrap(true);
        desc->setContentsMargins(24, 0, 0, 0);
        QFont df = desc->font();
        df.setPointSizeF(qMax(8.4, df.pointSizeF() - 0.8));
        desc->setFont(df);
        cardLayout->addWidget(desc);

        m_descLabels.append(desc);
        mainLayout->addWidget(card);
        *outCheck = cb;
    };

    // Card 1: Automatic update check over HTTPS
    addOptionCard(
        tr("Buscar actualizaciones automáticamente al iniciar"),
        s->autoCheckUpdates(),
        tr("Al abrir Mklipper, realiza una consulta HTTPS de solo lectura en GitHub para avisarte si existe una nueva versión. Si lo dejas desactivado, Mklipper no generará tráfico de red en segundo plano: en Linux Mint seguirás recibiendo actualizaciones mediante el Gestor de actualizaciones (APT) y podrás comprobar manualmente cuando quieras."),
        &m_autoCheckUpdates);

    // Card 2: In-app package installation via pkexec
    addOptionCard(
        tr("Permitir instalar actualizaciones desde la aplicación (vía pkexec)"),
        s->allowInAppUpdateInstall(),
        tr("Habilita el botón «Actualizar ahora» en la ventana de actualizaciones para descargar el paquete .deb (verificado con SHA-256) e instalarlo solicitando tu contraseña de administrador mediante pkexec. Si lo dejas desactivado, Mklipper nunca solicitará privilegios de administrador y las actualizaciones se realizarán solo desde el Gestor de actualizaciones de Linux Mint o descargando el paquete desde GitHub."),
        &m_allowInAppInstall);

    // Reassurance tip banner
    auto *tipCard = new QFrame(this);
    tipCard->setObjectName(QStringLiteral("mklipperTipCard"));
    auto *tipLayout = new QHBoxLayout(tipCard);
    tipLayout->setContentsMargins(12, 10, 12, 10);
    tipLayout->setSpacing(9);

    m_footerNoteIcon = new QLabel(tipCard);
    m_footerNoteIcon->setFixedSize(16, 16);
    tipLayout->addWidget(m_footerNoteIcon, 0, Qt::AlignTop);

    m_footerNoteLabel = new QLabel(
        tr("Podrás cambiar cualquiera de estas dos opciones en cualquier momento desde Configuración → General → Sistema y actualizaciones."),
        tipCard);
    m_footerNoteLabel->setWordWrap(true);
    QFont fnf = m_footerNoteLabel->font();
    fnf.setPointSizeF(qMax(8.3, fnf.pointSizeF() - 0.9));
    m_footerNoteLabel->setFont(fnf);
    tipLayout->addWidget(m_footerNoteLabel, 1);
    mainLayout->addWidget(tipCard);

    // Footer divider & buttons
    auto *divider = new QFrame(this);
    divider->setObjectName(QStringLiteral("mklipperDivider"));
    mainLayout->addWidget(divider);

    auto *btnRow = new QHBoxLayout;
    btnRow->setSpacing(8);

    m_policyBtn = new QPushButton(tr("Política de privacidad y permisos…"), this);
    m_policyBtn->setIconSize(QSize(14, 14));
    m_policyBtn->setCursor(Qt::PointingHandCursor);
    m_policyBtn->setToolTip(
        tr("Consulta qué datos guarda Mklipper en tu equipo, qué permisos del sistema utiliza y su política de cero telemetría."));
    connect(m_policyBtn, &QPushButton::clicked, this, &PrivacySetupDialog::showPrivacyPolicyRequested);

    m_saveBtn = new QPushButton(tr("Guardar preferencias"), this);
    m_saveBtn->setProperty("primary", true);
    m_saveBtn->setIconSize(QSize(15, 15));
    m_saveBtn->setCursor(Qt::PointingHandCursor);
    m_saveBtn->setDefault(true);
    connect(m_saveBtn, &QPushButton::clicked, this, &QDialog::accept);

    btnRow->addWidget(m_policyBtn);
    btnRow->addStretch();
    btnRow->addWidget(m_saveBtn);
    mainLayout->addLayout(btnRow);

    m_tooltipController = new HoverTooltipController(this);
    m_tooltipController->setConfig(TooltipConfig::fromSettings());
    m_tooltipController->attachNativeTooltips(this, TooltipCategory::ConfigHelp, true);

    refreshTheme();
    adjustSize();
}

void PrivacySetupDialog::refreshTheme()
{
    const QPalette appPal = QApplication::palette();
    setPalette(appPal);
    const ThemeTokens t = ThemeTokens::fromPalette(appPal);
    setWindowIcon(FlatIcons::appLogoIcon(t.accent));
    setStyleSheet(ThemeStyle::dialogStyleSheet(t));

    if (m_logoLabel) {
        m_logoLabel->setPixmap(FlatIcons::appLogoPixmap(t.accent, 40, devicePixelRatioF()));
    }
    if (m_subtitleLabel) {
        QPalette sp = appPal;
        sp.setColor(QPalette::WindowText, t.textSecondary);
        m_subtitleLabel->setPalette(sp);
    }
    for (QLabel *lbl : std::as_const(m_descLabels)) {
        if (!lbl) {
            continue;
        }
        QPalette dp = appPal;
        dp.setColor(QPalette::WindowText, t.textSecondary);
        lbl->setPalette(dp);
    }
    if (m_footerNoteIcon) {
        m_footerNoteIcon->setPixmap(FlatIcons::pixmap(FlatIcon::Info, t.accent, 16, devicePixelRatioF()));
    }
    if (m_policyBtn) {
        m_policyBtn->setIcon(FlatIcons::icon(FlatIcon::Lock, t.textPrimary, t.textPrimary, t.textMuted, 14));
    }
    if (m_saveBtn) {
        m_saveBtn->setIcon(FlatIcons::icon(FlatIcon::Check, t.accentFg, t.accentFg, t.textMuted, 15));
    }
    update();
}

bool PrivacySetupDialog::autoCheckUpdatesChecked() const
{
    return m_autoCheckUpdates && m_autoCheckUpdates->isChecked();
}

bool PrivacySetupDialog::allowInAppInstallChecked() const
{
    return m_allowInAppInstall && m_allowInAppInstall->isChecked();
}

void PrivacySetupDialog::setAutoCheckUpdatesChecked(bool checked)
{
    if (m_autoCheckUpdates) {
        m_autoCheckUpdates->setChecked(checked);
    }
}

void PrivacySetupDialog::setAllowInAppInstallChecked(bool checked)
{
    if (m_allowInAppInstall) {
        m_allowInAppInstall->setChecked(checked);
    }
}

void PrivacySetupDialog::applyAndSave()
{
    if (m_saved) {
        return;
    }
    m_saved = true;
    auto *s = MklipperSettings::self();
    s->setAutoCheckUpdates(autoCheckUpdatesChecked());
    s->setAllowInAppUpdateInstall(allowInAppInstallChecked());
    s->setPrivacyPromptCompleted(true);
    s->save();
}

void PrivacySetupDialog::done(int r)
{
    applyAndSave();
    QDialog::done(r);
}
