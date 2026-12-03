// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "qt_wallet_window.hpp"
#include <QApplication>
#include <QMessageBox>

int main(int argc, char** argv) {
    QApplication application(argc, argv);
    application.setApplicationName(QStringLiteral("CupidCoin Wallet"));
    try {
        cupid::require_crypto();
        cupid::qt_wallet::WalletWindow window;
        window.show();
        return application.exec();
    } catch (const std::exception& error) {
        QMessageBox::critical(nullptr, QStringLiteral("CupidCoin Wallet"),
                              QString::fromUtf8(error.what()));
        return 1;
    }
}
