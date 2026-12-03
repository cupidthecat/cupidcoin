// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "qt_wallet_window.hpp"
#include <QApplication>
#include <QCommandLineParser>
#include <QMessageBox>
#include <iostream>

int main(int argc, char** argv) {
    QApplication application(argc, argv);
    application.setApplicationName(QStringLiteral("CupidCoin Wallet"));
    QCommandLineParser parser;
    parser.addHelpOption();
    const QCommandLineOption network(QStringLiteral("network"),
        QStringLiteral("Choose regtest, private-test or testnet-v1."),
        QStringLiteral("profile"), QStringLiteral("regtest"));
    parser.addOption(network);
    parser.process(application);
    const auto params = cupid::test_network_params(parser.value(network).toStdString());
    if (!params || parser.values(network).size() > 1 || !parser.positionalArguments().isEmpty()) {
        std::cerr << "cupidcoin-qt: choose one test network with --network and use --help for options\n";
        return 1;
    }
    try {
        cupid::require_crypto();
        cupid::qt_wallet::WalletWindow window(*params);
        window.show();
        return application.exec();
    } catch (const std::exception& error) {
        QMessageBox::critical(nullptr, QStringLiteral("CupidCoin Wallet"),
                              QString::fromUtf8(error.what()));
        return 1;
    }
}
