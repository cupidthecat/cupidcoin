// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "qt_wallet_window.hpp"
#include "cupid/amount.hpp"
#include <openssl/crypto.h>
#include <QApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTabWidget>
#include <QTableWidget>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <algorithm>

namespace cupid::qt_wallet {
namespace {
constexpr std::uint64_t HISTORY_BLOCKS = 4;
constexpr std::uint64_t UTXO_PAGE = 64;

QString qtext(const std::string& text) { return QString::fromStdString(text); }
QString number(std::uint64_t value) { return QString::number(static_cast<qulonglong>(value)); }
QString digest(const Hash& value) { return qtext(hex(value)); }
QString money(Amount value) { return qtext(format_amount(value)); }
QString owner_address(const Hash& owner) {
    return qtext(address(owner, REGTEST_NETWORK, AddressFormat::bech32m));
}
QString yes_no(bool value) { return value ? QStringLiteral("Yes") : QStringLiteral("No"); }
std::filesystem::path native_path(const QString& value) {
    if (value.contains(QChar::Null)) throw Error("Invalid path");
    return std::filesystem::path(QFile::encodeName(value).toStdString());
}

QLabel* plain_label(const QString& text = {}) {
    auto* label = new QLabel(text);
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(true);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    return label;
}

QPushButton* button(const QString& text, const char* name) {
    auto* result = new QPushButton(text);
    result->setObjectName(QString::fromLatin1(name));
    return result;
}

QLineEdit* field(const char* name) {
    auto* result = new QLineEdit;
    result->setObjectName(QString::fromLatin1(name));
    return result;
}

QTableWidget* table(const QStringList& labels, const char* name) {
    auto* result = new QTableWidget(0, static_cast<int>(labels.size()));
    result->setObjectName(QString::fromLatin1(name));
    result->setHorizontalHeaderLabels(labels);
    result->setEditTriggers(QAbstractItemView::NoEditTriggers);
    result->setSelectionBehavior(QAbstractItemView::SelectRows);
    result->setAlternatingRowColors(true);
    result->setSortingEnabled(false);
    result->verticalHeader()->hide();
    result->horizontalHeader()->setDefaultSectionSize(140);
    result->horizontalHeader()->setStretchLastSection(true);
    return result;
}

void cells(QTableWidget* view, int row, const QStringList& values) {
    for (qsizetype column = 0; column < values.size(); ++column)
        view->setItem(row, static_cast<int>(column), new QTableWidgetItem(values[column]));
}

// Qt's implicitly shared strings and editor internals cannot be guaranteed
// to erase every copy. Clear our copies and editor fields on every exit.
void clear_field(QLineEdit& field) {
    auto text = field.text();
    text.fill(QChar::Null);
    field.setText(QString{});
}

class Secret {
public:
    explicit Secret(QLineEdit& field) {
        auto text = field.text();
        bytes_ = text.toUtf8();
        text.fill(QChar::Null);
        clear_field(field);
    }
    ~Secret() {
        if (!bytes_.isEmpty()) OPENSSL_cleanse(bytes_.data(), static_cast<std::size_t>(bytes_.size()));
    }
    Secret(const Secret&) = delete;
    Secret& operator=(const Secret&) = delete;
    std::span<const Byte> value() const {
        return {reinterpret_cast<const Byte*>(bytes_.constData()), static_cast<std::size_t>(bytes_.size())};
    }
private:
    QByteArray bytes_;
};

/** Prompt and invoke the operation while passphrase bytes remain scoped. */
bool passphrase(QWidget* parent, const QString& title, bool confirm,
                const std::function<void(std::span<const Byte>)>& perform) {
    QDialog dialog(parent);
    dialog.setWindowTitle(title);
    auto* layout = new QFormLayout(&dialog);
    auto* first = field("passphrase");
    auto* second = field("passphraseConfirm");
    second->setParent(&dialog);
    for (auto* edit : {first, second}) {
        edit->setEchoMode(QLineEdit::Password);
        // One extra character ensures pasted oversize secrets are rejected,
        // rather than silently truncated to a usable maximum-length secret.
        edit->setMaxLength(static_cast<int>(MAX_WALLET_PASSPHRASE_BYTES + 1));
        edit->setInputMethodHints(Qt::ImhHiddenText | Qt::ImhSensitiveData |
                                  Qt::ImhNoPredictiveText | Qt::ImhNoAutoUppercase);
    }
    layout->addRow(QStringLiteral("Passphrase"), first);
    if (confirm) layout->addRow(QStringLiteral("Confirm passphrase"), second);
    else second->hide();
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    layout->addRow(buttons);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    first->setFocus();
    const bool accepted = dialog.exec() == QDialog::Accepted;
    Secret secret(*first);
    Secret verification(*second);
    if (!accepted) return false;
    const auto value = secret.value();
    if (value.empty() || value.size() > MAX_WALLET_PASSPHRASE_BYTES ||
        std::find(value.begin(), value.end(), Byte{}) != value.end())
        throw Error("Passphrase must contain 1..1024 non-NUL UTF-8 bytes");
    if (confirm && (value.size() < MIN_NEW_WALLET_PASSPHRASE_BYTES ||
        verification.value().size() != value.size() ||
        CRYPTO_memcmp(verification.value().data(), value.data(), value.size()) != 0))
        throw Error("New passphrases must match and contain at least 12 UTF-8 bytes");
    perform(value);
    return true;
}

bool confirm(QWidget* parent, const QString& title, const QString& message) {
    QMessageBox box(QMessageBox::Question, title, message, QMessageBox::Yes | QMessageBox::No, parent);
    box.setTextFormat(Qt::PlainText);
    box.setDefaultButton(QMessageBox::No);
    return box.exec() == QMessageBox::Yes;
}

QString review_description(const PaymentReview& review) {
    return QStringLiteral("Recipient: %1\nAmount: %2\nFee: %3\nAmount + fee: %4\n"
                          "Change: %5\nChange address: %6\nInputs: %7 | Signed bytes: %8\n"
                          "Transaction ID: %9\nSelected tip: %10")
        .arg(owner_address(review.recipient), money(review.amount), money(review.fee),
             money(review.amount + review.fee), money(review.change_amount), owner_address(review.change.owner))
        .arg(number(review.input_count), number(review.bytes), digest(review.txid), digest(review.tip));
}
} // namespace

WalletWindow::WalletWindow(QWidget* parent) : QMainWindow(parent) {
    setWindowTitle(QStringLiteral("CupidCoin Wallet — Regtest"));
    resize(1120, 820);
    auto* central = new QWidget;
    setCentralWidget(central);
    auto* layout = new QVBoxLayout(central);
    auto* title = plain_label(QStringLiteral("CupidCoin Wallet  |  Regtest only"));
    auto font = title->font();
    font.setPointSize(font.pointSize() + 4);
    font.setBold(true);
    title->setFont(font);
    layout->addWidget(title);
    layout->addWidget(plain_label(QStringLiteral(
        "Stop the local node before connecting. This window owns the data-directory lock; it does not run a peer service or use RPC.")));

    auto* connections = new QGroupBox(QStringLiteral("Local files"));
    auto* paths = new QFormLayout(connections);
    node_path_ = field("nodePath");
    node_path_->setPlaceholderText(QStringLiteral("Existing Linux regtest data directory"));
    node_browse_ = button(QStringLiteral("Browse…"), "nodeBrowse");
    node_open_ = button(QStringLiteral("Connect"), "nodeConnect");
    node_close_ = button(QStringLiteral("Disconnect"), "nodeDisconnect");
    auto* node_row = new QHBoxLayout;
    node_row->addWidget(node_path_, 1);
    for (auto* item : {node_browse_, node_open_, node_close_}) node_row->addWidget(item);
    paths->addRow(QStringLiteral("Node directory"), node_row);
    node_state_ = plain_label();
    paths->addRow(node_state_);

    vault_path_ = field("vaultPath");
    vault_path_->setPlaceholderText(QStringLiteral("Explicit encrypted HD vault file"));
    vault_browse_ = button(QStringLiteral("Browse…"), "vaultBrowse");
    vault_open_ = button(QStringLiteral("Open"), "vaultOpen");
    vault_create_ = button(QStringLiteral("Create"), "vaultCreate");
    vault_close_ = button(QStringLiteral("Close"), "vaultClose");
    auto* vault_row = new QHBoxLayout;
    vault_row->addWidget(vault_path_, 1);
    for (auto* item : {vault_browse_, vault_open_, vault_create_, vault_close_}) vault_row->addWidget(item);
    paths->addRow(QStringLiteral("Vault file"), vault_row);
    vault_state_ = plain_label();
    paths->addRow(vault_state_);
    backup_ = button(QStringLiteral("Back up vault…"), "vaultBackup");
    restore_ = button(QStringLiteral("Restore backup…"), "vaultRestore");
    auto* backup_row = new QHBoxLayout;
    backup_row->addWidget(backup_);
    backup_row->addWidget(restore_);
    backup_row->addStretch();
    paths->addRow(backup_row);
    layout->addWidget(connections);

    auto* tabs = new QTabWidget;
    tabs->setObjectName(QStringLiteral("walletTabs"));
    auto* overview = new QWidget;
    auto* overview_layout = new QVBoxLayout(overview);
    balance_ = plain_label();
    balance_->setObjectName(QStringLiteral("balanceText"));
    overview_layout->addWidget(balance_);
    overview_layout->addWidget(plain_label(QStringLiteral(
        "Confirmed and next-block mature totals include reserved coins. See UTXOs for individual reservations.")));
    refresh_ = button(QStringLiteral("Refresh public views"), "refreshViews");
    overview_layout->addWidget(refresh_, 0, Qt::AlignLeft);
    auto* receive_group = new QGroupBox(QStringLiteral("Receive"));
    auto* receive_layout = new QVBoxLayout(receive_group);
    receive_address_ = field("receiveAddress");
    receive_address_->setReadOnly(true);
    receive_address_->setPlaceholderText(QStringLiteral("Issue a new address to receive regtest coins"));
    receive_layout->addWidget(receive_address_);
    receive_ = button(QStringLiteral("New receive address"), "receiveNew");
    receive_layout->addWidget(receive_, 0, Qt::AlignLeft);
    receive_layout->addWidget(plain_label(QStringLiteral(
        "The vault persists each issued index before displaying its address. Back up after issuance; older snapshots may need recovery scanning.")));
    overview_layout->addWidget(receive_group);
    overview_layout->addStretch();
    tabs->addTab(overview, QStringLiteral("Overview / receive"));

    auto* activity = new QWidget;
    auto* activity_layout = new QVBoxLayout(activity);
    history_range_ = plain_label();
    history_older_ = button(QStringLiteral("Older blocks"), "historyOlder");
    history_latest_ = button(QStringLiteral("Latest blocks"), "historyLatest");
    auto* history_row = new QHBoxLayout;
    history_row->addWidget(history_range_, 1);
    history_row->addWidget(history_older_);
    history_row->addWidget(history_latest_);
    activity_layout->addLayout(history_row);
    history_ = table({QStringLiteral("Transaction ID"), QStringLiteral("Height"), QStringLiteral("Confirmations"),
        QStringLiteral("Coinbase"), QStringLiteral("Received"), QStringLiteral("Spent")}, "historyTable");
    activity_layout->addWidget(history_, 2);
    activity_layout->addWidget(plain_label(QStringLiteral(
        "Local pending activity (may disappear). Amounts are gross across issued addresses, including internal transfers.")));
    pending_ = table({QStringLiteral("Transaction ID"), QStringLiteral("Received"), QStringLiteral("Spent")}, "pendingTable");
    activity_layout->addWidget(pending_, 1);
    tabs->addTab(activity, QStringLiteral("Activity"));

    auto* coins = new QWidget;
    auto* coin_layout = new QVBoxLayout(coins);
    coin_layout->addWidget(plain_label(QStringLiteral(
        "Selected confirmed UTXOs, 64 per page. Reservation reflects current local pending state. Inspection only; no coin-control signing.")));
    utxos_ = table({QStringLiteral("Transaction ID"), QStringLiteral("Index"), QStringLiteral("Owner address"),
        QStringLiteral("Amount"), QStringLiteral("Height"), QStringLiteral("Coinbase"),
        QStringLiteral("Mature next block"), QStringLiteral("Reserved")}, "utxoTable");
    coin_layout->addWidget(utxos_, 1);
    auto* coin_row = new QHBoxLayout;
    utxo_first_ = button(QStringLiteral("First page"), "utxoFirst");
    utxo_next_ = button(QStringLiteral("Next page"), "utxoNext");
    coin_row->addWidget(utxo_first_);
    coin_row->addWidget(utxo_next_);
    coin_row->addStretch();
    coin_layout->addLayout(coin_row);
    tabs->addTab(coins, QStringLiteral("UTXOs"));

    auto* send = new QWidget;
    auto* send_layout = new QVBoxLayout(send);
    auto* payment_fields = new QFormLayout;
    recipient_ = field("paymentRecipient");
    recipient_->setMaxLength(113);
    amount_ = field("paymentAmount");
    fee_ = field("paymentFee");
    amount_->setMaxLength(33);
    fee_->setMaxLength(33);
    amount_->setPlaceholderText(QStringLiteral("e.g. 1.25000000"));
    fee_->setPlaceholderText(QStringLiteral("Explicit fee, e.g. 0.00001000"));
    payment_fields->addRow(QStringLiteral("Recipient address"), recipient_);
    payment_fields->addRow(QStringLiteral("Amount (coins)"), amount_);
    payment_fields->addRow(QStringLiteral("Fee (coins)"), fee_);
    send_layout->addLayout(payment_fields);
    fee_observe_ = button(QStringLiteral("Observe recent fees"), "feeObserve");
    send_layout->addWidget(fee_observe_, 0, Qt::AlignLeft);
    fee_state_ = plain_label(QStringLiteral("Use an explicit fee. Historical observations do not predict confirmation."));
    send_layout->addWidget(fee_state_);
    prepare_ = button(QStringLiteral("Prepare signed review…"), "paymentPrepare");
    send_layout->addWidget(prepare_, 0, Qt::AlignLeft);
    review_text_ = new QPlainTextEdit;
    review_text_->setObjectName(QStringLiteral("paymentReview"));
    review_text_->setReadOnly(true);
    review_text_->setPlaceholderText(QStringLiteral("No signed payment prepared"));
    send_layout->addWidget(review_text_, 1);
    auto* payment_actions = new QHBoxLayout;
    export_ = button(QStringLiteral("Export signed file…"), "paymentExport");
    submit_ = button(QStringLiteral("Queue locally…"), "paymentSubmit");
    discard_ = button(QStringLiteral("Discard review"), "paymentDiscard");
    for (auto* item : {export_, submit_, discard_}) payment_actions->addWidget(item);
    payment_actions->addStretch();
    send_layout->addLayout(payment_actions);
    send_layout->addWidget(plain_label(QStringLiteral(
        "Preparing a payment consumes a change index. Export does not reserve inputs. Local queueing does not broadcast until a peer service runs.")));
    tabs->addTab(send, QStringLiteral("Pay"));
    layout->addWidget(tabs, 1);
    status_ = plain_label(QStringLiteral("Choose a vault file and, for chain queries, a local data directory."));
    status_->setObjectName(QStringLiteral("walletStatus"));
    layout->addWidget(status_);

    connect(node_browse_, &QPushButton::clicked, this, [this] {
        const auto path = QFileDialog::getExistingDirectory(this, QStringLiteral("Choose local regtest directory"));
        if (!path.isEmpty()) node_path_->setText(path);
    });
    connect(node_open_, &QPushButton::clicked, this, [this] { action([&] {
        controller_.attach_node(native_path(node_path_->text()));
        status(QStringLiteral("Local node connected."));
        refresh_views();
    }); });
    connect(node_close_, &QPushButton::clicked, this, [this] { action([&] {
        controller_.detach_node();
        clear_views();
        status(QStringLiteral("Local node disconnected; data-directory lock released."));
    }); });
    connect(vault_browse_, &QPushButton::clicked, this, [this] {
        const auto path = QFileDialog::getOpenFileName(this, QStringLiteral("Choose encrypted HD vault"));
        if (!path.isEmpty()) vault_path_->setText(path);
    });
    connect(vault_open_, &QPushButton::clicked, this, [this] { action([&] {
        const auto path = native_path(vault_path_->text());
        if (passphrase(this, QStringLiteral("Open vault"), false, [&](auto secret) {
            controller_.open_vault(path, secret);
        })) {
            status(QStringLiteral("Vault opened; private keys are not retained."));
            refresh_views();
        }
    }); });
    connect(vault_create_, &QPushButton::clicked, this, [this] { action([&] {
        if (vault_path_->text().isEmpty()) {
            const auto path = QFileDialog::getSaveFileName(this, QStringLiteral("Create a new encrypted vault"));
            if (path.isEmpty()) return;
            vault_path_->setText(path);
        }
        const auto path = native_path(vault_path_->text());
        if (passphrase(this, QStringLiteral("New vault passphrase"), true, [&](auto secret) {
            controller_.create_vault(path, secret);
        })) {
            status(QStringLiteral("New encrypted vault created."));
            refresh_views();
        }
    }); });
    connect(vault_close_, &QPushButton::clicked, this, [this] { action([&] {
        controller_.close_vault();
        receive_address_->clear();
        clear_views();
        status(QStringLiteral("Vault closed."));
    }); });
    connect(backup_, &QPushButton::clicked, this, [this] { action([&] { backup_vault(); }); });
    connect(restore_, &QPushButton::clicked, this, [this] { action([&] { restore_vault(); }); });
    connect(receive_, &QPushButton::clicked, this, [this] { action([&] {
        if (passphrase(this, QStringLiteral("Issue receiving address"), false, [&](auto secret) {
            receive_address_->setText(owner_address(controller_.receive(secret).owner));
        })) {
            status(QStringLiteral("New receiving address issued and persisted."));
            refresh_views();
        }
    }); });
    connect(refresh_, &QPushButton::clicked, this, [this] { action([&] {
        refresh_views();
        status(QStringLiteral("Public views refreshed."));
    }); });
    connect(history_older_, &QPushButton::clicked, this, [this] { action([&] {
        const auto start = history_first_ > HISTORY_BLOCKS ? history_first_ - HISTORY_BLOCKS : 1;
        show_history(controller_.history(start, history_first_ - start));
    }); });
    connect(history_latest_, &QPushButton::clicked, this, [this] { action([&] {
        const auto height = controller_.chain().tip_header().height;
        show_history(controller_.history(height >= HISTORY_BLOCKS ? height - HISTORY_BLOCKS + 1 : 1, HISTORY_BLOCKS));
    }); });
    connect(utxo_first_, &QPushButton::clicked, this, [this] { action([&] {
        show_utxos(controller_.utxos(UTXO_PAGE));
    }); });
    connect(utxo_next_, &QPushButton::clicked, this, [this] { action([&] {
        if (utxo_cursor_) show_utxos(controller_.utxos(UTXO_PAGE, utxo_cursor_));
    }); });
    connect(fee_observe_, &QPushButton::clicked, this, [this] { action([&] {
        const auto observation = controller_.observe_fees();
        fee_state_->setText(observation.rate_per_kb
            ? QStringLiteral("%1 coins per 1,000 framed bytes; %2 transactions across %3 sampled blocks. %4")
                .arg(money(*observation.rate_per_kb), number(observation.transactions), number(observation.sample_blocks),
                     observation.status == FeeObservationStatus::low_sample ? QStringLiteral("Low sample.") : QStringLiteral("Historical only."))
            : QStringLiteral("No observed transaction fee data in recent selected blocks."));
    }); });
    connect(prepare_, &QPushButton::clicked, this, [this] { action([&] { prepare_payment(); }); });
    connect(export_, &QPushButton::clicked, this, [this] { action([&] { finish_payment(true); }); });
    connect(submit_, &QPushButton::clicked, this, [this] { action([&] { finish_payment(false); }); });
    connect(discard_, &QPushButton::clicked, this, [this] { action([&] {
        controller_.discard();
        status(QStringLiteral("Payment review discarded. Its change index remains issued."));
    }); });
    clear_views();
    update_controls();
}

void WalletWindow::status(const QString& message) { status_->setText(message); }

void WalletWindow::action(const std::function<void()>& perform) {
    try { perform(); }
    catch (const std::exception& error) {
        status(QStringLiteral("Error: %1").arg(QString::fromUtf8(error.what())));
        clear_views();
    }
    update_controls();
}

void WalletWindow::clear_views() {
    balance_->setText(QStringLiteral("Balance unavailable; connect a node and open a vault, then refresh."));
    history_->setRowCount(0);
    pending_->setRowCount(0);
    utxos_->setRowCount(0);
    history_range_->setText(QStringLiteral("No confirmed history page"));
    history_first_ = 1;
    utxo_cursor_.reset();
    fee_state_->setText(QStringLiteral("Use an explicit fee. Historical observations do not predict confirmation."));
}

void WalletWindow::update_controls() {
    const bool node = controller_.has_node(), vault = controller_.has_vault();
    const bool ready = node && vault, review = controller_.has_review();
    node_path_->setReadOnly(node);
    node_browse_->setEnabled(!node);
    node_open_->setEnabled(!node);
    node_close_->setEnabled(node);
    node_state_->setText(node ? QStringLiteral("Connected exclusively to the local node directory.")
                              : QStringLiteral("Local node disconnected."));
    vault_path_->setReadOnly(vault);
    for (auto* item : {vault_browse_, vault_open_, vault_create_, restore_}) item->setEnabled(!vault);
    vault_close_->setEnabled(vault);
    backup_->setEnabled(vault);
    receive_->setEnabled(vault && !review && controller_.owners().size() < MAX_WATCH_OWNERS);
    vault_state_->setText(vault
        ? QStringLiteral("%1 receiving | %2 change addresses (public snapshot; reopen after external changes)")
            .arg(number(controller_.state().receive_count), number(controller_.state().change_count))
        : QStringLiteral("No vault open."));
    if (!vault) receive_address_->clear();
    for (auto* item : {refresh_, history_latest_, utxo_first_}) item->setEnabled(ready);
    history_older_->setEnabled(ready && history_first_ > 1);
    utxo_next_->setEnabled(ready && utxo_cursor_.has_value());
    fee_observe_->setEnabled(node);
    for (auto* item : {recipient_, amount_, fee_}) item->setEnabled(ready && !review);
    prepare_->setEnabled(ready && !review && !controller_.owners().empty() &&
                         controller_.owners().size() < MAX_HD_SPEND_OWNERS);
    for (auto* item : {export_, submit_, discard_}) item->setEnabled(review);
    if (!review) {
        review_.reset();
        review_text_->clear();
    }
}

void WalletWindow::refresh_views() {
    clear_views();
    if (!controller_.has_node() || !controller_.has_vault()) return;
    const auto balance = controller_.balance();
    const auto history = controller_.history(balance.tip_height >= HISTORY_BLOCKS
        ? balance.tip_height - HISTORY_BLOCKS + 1 : 1, HISTORY_BLOCKS);
    const auto pending = controller_.pending();
    const auto coins = controller_.utxos(UTXO_PAGE);
    balance_->setText(QStringLiteral("Confirmed: %1 coins\nMature next block: %2 coins\nSelected height: %3\nTip: %4")
        .arg(money(balance.confirmed), money(balance.mature_next_block), number(balance.tip_height), digest(balance.tip)));
    show_history(history);
    show_pending(pending);
    show_utxos(coins);
}

void WalletWindow::show_history(const HistoryPage& page) {
    history_first_ = page.first_height;
    const auto last = page.next_height ? *page.next_height - 1 : page.tip_height;
    history_range_->setText(page.first_height > page.tip_height ? QStringLiteral("No confirmed blocks")
        : QStringLiteral("Selected blocks %1–%2 of %3").arg(number(page.first_height), number(last), number(page.tip_height)));
    history_->setRowCount(static_cast<int>(page.entries.size()));
    for (std::size_t i = 0; i < page.entries.size(); ++i) {
        const auto& entry = page.entries[i];
        cells(history_, static_cast<int>(i), {digest(entry.txid), number(entry.height), number(entry.confirmations),
            yes_no(entry.coinbase), money(entry.received), money(entry.spent)});
    }
}

void WalletWindow::show_pending(const PendingHistory& page) {
    pending_->setRowCount(static_cast<int>(page.entries.size()));
    for (std::size_t i = 0; i < page.entries.size(); ++i) {
        const auto& entry = page.entries[i];
        cells(pending_, static_cast<int>(i), {digest(entry.txid), money(entry.received), money(entry.spent)});
    }
}

void WalletWindow::show_utxos(const WatchUtxoPage& page) {
    utxo_cursor_ = page.cursor;
    utxos_->setRowCount(static_cast<int>(page.entries.size()));
    for (std::size_t i = 0; i < page.entries.size(); ++i) {
        const auto& entry = page.entries[i];
        cells(utxos_, static_cast<int>(i), {digest(entry.key.point.txid), number(entry.key.point.index),
            owner_address(entry.key.owner), money(entry.amount), number(entry.height), yes_no(entry.coinbase),
            yes_no(entry.mature_next_block), yes_no(entry.reserved)});
    }
}

void WalletWindow::prepare_payment() {
    if (recipient_->text().size() > 112 || amount_->text().size() > 32 || fee_->text().size() > 32)
        throw Error("Recipient or amount text exceeds the supported length");
    const auto recipient = parse_address(recipient_->text().toStdString(), REGTEST_NETWORK);
    const auto amount = parse_amount(amount_->text().toStdString());
    const auto fee = parse_amount(fee_->text().toStdString());
    if (amount == 0 || fee > MAX_MONEY - amount) throw Error("Invalid payment amount or fee");
    if (!confirm(this, QStringLiteral("Prepare a signed regtest payment"),
        QStringLiteral("Recipient: %1\nAmount: %2\nFee: %3\n\n"
                       "Reserve a new change address and sign for review? Nothing will be queued or exported yet.")
            .arg(owner_address(recipient), money(amount), money(fee)))) return;
    if (passphrase(this, QStringLiteral("Sign payment for review"), false, [&](auto secret) {
        review_ = controller_.prepare(recipient, amount, fee, secret);
        review_text_->setPlainText(review_description(*review_));
    })) {
        status(QStringLiteral("Signed review ready. Nothing has been queued or exported."));
        refresh_views();
    }
}

void WalletWindow::finish_payment(bool export_file) {
    if (!review_) throw Error("No signed payment review");
    QString destination;
    if (export_file) {
        destination = QFileDialog::getSaveFileName(this, QStringLiteral("Export signed transaction to a new file"));
        if (destination.isEmpty()) return;
    }
    if (!confirm(this, export_file ? QStringLiteral("Confirm signed file export") : QStringLiteral("Confirm local payment queue"),
        review_description(*review_) + (export_file
            ? QStringLiteral("\n\nExport this exact transaction? Inputs will not be reserved.")
            : QStringLiteral("\n\nQueue this exact transaction in the local mempool?")))) return;
    const auto id = review_->txid;
    if (export_file) {
        controller_.export_payment(id, native_path(destination));
        status(QStringLiteral("Signed transaction exported: %1").arg(digest(id)));
    } else {
        const auto submitted = controller_.submit(id);
        status(QStringLiteral("Queued locally: %1").arg(digest(submitted)));
    }
    refresh_views();
}

void WalletWindow::backup_vault() {
    const auto destination = QFileDialog::getSaveFileName(this, QStringLiteral("New encrypted backup file"));
    if (destination.isEmpty()) return;
    const auto path = native_path(destination);
    passphrase(this, QStringLiteral("Unlock source vault for backup"), false, [&](auto source) {
        if (passphrase(this, QStringLiteral("New backup passphrase"), true, [&](auto secret) {
            controller_.backup(path, source, secret);
        })) status(QStringLiteral("Encrypted backup created; keep it private and update after issuance."));
    });
}

void WalletWindow::restore_vault() {
    const auto source = QFileDialog::getOpenFileName(this, QStringLiteral("Choose encrypted backup"));
    if (source.isEmpty()) return;
    const auto destination = QFileDialog::getSaveFileName(this, QStringLiteral("Restore into a new vault file"));
    if (destination.isEmpty() || !confirm(this, QStringLiteral("Restore backup"),
        QStringLiteral("A backup contains issuance counts from its creation. An older snapshot may require "
                       "recovery scanning and advancing indices before issuing or spending. Restore only into a new file?"))) return;
    const auto source_path = native_path(source), destination_path = native_path(destination);
    passphrase(this, QStringLiteral("Unlock backup"), false, [&](auto secret) {
        if (passphrase(this, QStringLiteral("New restored vault passphrase"), true, [&](auto replacement) {
            controller_.restore(source_path, secret, destination_path, replacement);
        })) {
            vault_path_->setText(destination);
            status(QStringLiteral("Backup restored. Verify issuance counts before using older snapshots."));
            refresh_views();
        }
    });
}
} // namespace cupid::qt_wallet
