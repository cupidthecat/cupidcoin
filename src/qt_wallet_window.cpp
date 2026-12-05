// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "qt_wallet_window.hpp"
#include "cupid/amount.hpp"
#include <openssl/crypto.h>
#include <QApplication>
#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QFileDialog>
#include <QFormLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <algorithm>
#include <charconv>

namespace cupid::qt_wallet {
namespace {
constexpr std::uint64_t HISTORY_BLOCKS = 4;
constexpr std::uint64_t UTXO_PAGE = 64;

QString qtext(const std::string& text) { return QString::fromStdString(text); }
QString number(std::uint64_t value) { return QString::number(static_cast<qulonglong>(value)); }
QString digest(const Hash& value) { return qtext(hex(value)); }
QString money(Amount value) { return qtext(format_amount(value)); }
QString format_owner(const Hash& owner, std::uint32_t network) {
    return qtext(address(owner, network, AddressFormat::bech32m));
}
QString profile_name(std::uint32_t network) {
    return qtext(std::string(test_network_name(network)));
}
QString yes_no(bool value) { return value ? QStringLiteral("Yes") : QStringLiteral("No"); }
Amount integer_rate(const QString& field) {
    const auto text = field.toStdString();
    Amount rate = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), rate);
    if (text.empty() || text.size() > 20 || parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
        throw Error("Enter an unsigned integer rate in atomic units per 1,000 framed bytes");
    return rate;
}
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

QString review_description(const PaymentReview& review, std::uint32_t network) {
    auto description = QStringLiteral("Recipient: %1\nAmount: %2\nFee: %3\nAmount + fee: %4\n"
                          "Change: %5\nChange address: %6\nInputs: %7 | Signed size: %8 bytes\n"
                          "Transaction ID: %9\nSelected tip: %10")
        .arg(format_owner(review.recipient, network), money(review.amount), money(review.fee),
             money(review.amount + review.fee), money(review.change_amount), format_owner(review.change.owner, network))
        .arg(number(review.input_count), number(review.bytes), digest(review.txid),
             review.offline ? QStringLiteral("Unavailable (offline; inputs not proven unspent)") : digest(review.tip));
    description += QStringLiteral("\nChange index: %1").arg(number(review.change.index));
    if (review.replaced)
        description += QStringLiteral("\nOriginal payment ID: %1\nOriginal fee: %2\nFee increase: %3")
            .arg(digest(review.replaced->txid), money(review.replaced->fee), money(review.fee - review.replaced->fee));
    if (review.rate_per_kb)
        description += QStringLiteral("\nRequested rate: %1 atomic units per 1,000 framed bytes\nFramed size: %2 bytes")
            .arg(number(*review.rate_per_kb), number(review.bytes + 4));
    if (review.policy) {
        const auto costs = wallet_fee_costs(*review.policy);
        description += QStringLiteral("\nFee at requested rate: %1\nExtra no-change fee: %2\n"
            "Fee cap: %3 | Extra fee cap: %4\nFuture rate: %5 | Minimum change: %6\n"
            "Input limit: %7 | Consolidation preference: %8")
            .arg(money(review.fee - review.excess_fee), money(review.excess_fee),
                 money(review.policy->max_fee), money(review.policy->max_no_change_excess),
                 number(review.policy->future_rate_per_kb), money(costs.minimum_change),
                 number(review.policy->max_inputs), yes_no(review.policy->consolidate));
    }
    return description;
}

QString input_description(const PaymentReview& review, std::uint32_t network) {
    QString description;
    for (const auto& [point, output] : review.policy_inputs) {
        description += QStringLiteral("%1:%2\n%3 coins | %4\n")
            .arg(digest(point.txid), number(point.index), money(output.amount), format_owner(output.owner, network));
    }
    return description;
}

bool confirm_policy(QWidget* parent, const PaymentReview& review, std::uint32_t network) {
    QMessageBox box(QMessageBox::Question, QStringLiteral("Authorize exact fee and transaction"),
        review_description(review, network) +
        QStringLiteral("\n\nSign this exact transaction locally? Nothing will be queued or exported."),
        QMessageBox::Yes | QMessageBox::No, parent);
    box.setTextFormat(Qt::PlainText);
    box.setDefaultButton(QMessageBox::No);
    box.setDetailedText(input_description(review, network));
    return box.exec() == QMessageBox::Yes;
}
} // namespace

WalletWindow::WalletWindow(ConsensusParams params, QWidget* parent) : QMainWindow(parent), controller_(params) {
    const auto profile = profile_name(controller_.network());
    setWindowTitle(QStringLiteral("CupidCoin Wallet — %1").arg(profile));
    resize(1120, 820);
    auto* central = new QWidget;
    setCentralWidget(central);
    auto* layout = new QVBoxLayout(central);
    auto* title = plain_label(QStringLiteral("CupidCoin Wallet · %1").arg(profile));
    auto font = title->font();
    font.setPointSize(font.pointSize() + 4);
    font.setBold(true);
    title->setFont(font);
    layout->addWidget(title);
    layout->addWidget(plain_label(QStringLiteral(
        "RPC connects to an authenticated local service without owning its data directory. Direct mode requires the node to be stopped. Vault-only operations work offline.")));

    auto* connections = new QGroupBox(QStringLiteral("Local files"));
    auto* paths = new QFormLayout(connections);
    node_path_ = field("nodePath");
    node_path_->setPlaceholderText(QStringLiteral("Existing Linux %1 data directory").arg(profile));
    node_browse_ = button(QStringLiteral("Browse…"), "nodeBrowse");
    node_open_ = button(QStringLiteral("Direct"), "nodeConnect");
    rpc_open_ = button(QStringLiteral("RPC"), "rpcConnect");
    node_close_ = button(QStringLiteral("Disconnect"), "nodeDisconnect");
    auto* node_row = new QHBoxLayout;
    node_row->addWidget(node_path_, 1);
    for (auto* item : {node_browse_, rpc_open_, node_open_, node_close_}) node_row->addWidget(item);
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
    rotate_ = button(QStringLiteral("Change passphrase…"), "vaultRotate");
    auto* backup_row = new QHBoxLayout;
    backup_row->addWidget(backup_);
    backup_row->addWidget(restore_);
    backup_row->addWidget(rotate_);
    backup_row->addStretch();
    paths->addRow(backup_row);
    auto* watch_row = new QHBoxLayout;
    watch_open_ = button(QStringLiteral("Watch addresses…"), "watchOpen");
    watch_close_ = button(QStringLiteral("Close watch set"), "watchClose");
    recovery_preview_ = button(QStringLiteral("Preview recovery…"), "recoveryPreview");
    recovery_advance_ = button(QStringLiteral("Advance recovery counts…"), "recoveryAdvance");
    resume_issuance_ = button(QStringLiteral("Resume issuance…"), "resumeIssuance");
    for (auto* item : {watch_open_, watch_close_, recovery_preview_, recovery_advance_, resume_issuance_})
        watch_row->addWidget(item);
    watch_row->addStretch();
    paths->addRow(watch_row);
    auto* scan_row = new QHBoxLayout;
    recovery_scan_ = button(QStringLiteral("Scan confirmed recovery…"), "recoveryScan");
    issued_page_ = button(QStringLiteral("Inspect issued page…"), "issuedPage");
    clear_page_ = button(QStringLiteral("Clear page scope"), "clearPage");
    for (auto* item : {recovery_scan_, issued_page_, clear_page_}) scan_row->addWidget(item);
    scan_row->addStretch();
    paths->addRow(scan_row);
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
    receive_address_->setPlaceholderText(QStringLiteral("Issue a new %1 address").arg(profile));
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
    history_range_->setObjectName(QStringLiteral("historyRange"));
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
    pending_->setSelectionMode(QAbstractItemView::SingleSelection);
    activity_layout->addWidget(pending_, 1);
    replace_ = button(QStringLiteral("Prepare fee bump…"), "pendingFeeBump");
    activity_layout->addWidget(replace_, 0, Qt::AlignLeft);
    tabs->addTab(activity, QStringLiteral("Activity"));

    auto* coins = new QWidget;
    auto* coin_layout = new QVBoxLayout(coins);
    coin_layout->addWidget(plain_label(QStringLiteral(
        "Selected confirmed UTXOs, 64 per page. Reservation reflects current local pending state. Inspection only; no coin-control signing.")));
    utxos_ = table({QStringLiteral("Transaction ID"), QStringLiteral("Index"), QStringLiteral("Owner address"),
        QStringLiteral("Amount"), QStringLiteral("Height"), QStringLiteral("Coinbase"),
        QStringLiteral("Mature next block"), QStringLiteral("Reserved"), QStringLiteral("Effective value now"),
        QStringLiteral("Future dust"), QStringLiteral("Eligible now")}, "utxoTable");
    coin_layout->addWidget(utxos_, 1);
    auto* coin_row = new QHBoxLayout;
    utxo_first_ = button(QStringLiteral("First page"), "utxoFirst");
    utxo_next_ = button(QStringLiteral("Next page"), "utxoNext");
    utxo_assess_ = button(QStringLiteral("Assess at fee rates…"), "utxoAssess");
    coin_row->addWidget(utxo_first_);
    coin_row->addWidget(utxo_next_);
    coin_row->addWidget(utxo_assess_);
    coin_row->addStretch();
    coin_layout->addLayout(coin_row);
    utxo_fee_state_ = plain_label(QStringLiteral("Enter fee rates to classify the displayed UTXOs."));
    utxo_fee_state_->setObjectName(QStringLiteral("utxoFeeState"));
    coin_layout->addWidget(utxo_fee_state_);
    tabs->addTab(coins, QStringLiteral("UTXOs"));

    auto* send = new QWidget;
    auto* send_layout = new QVBoxLayout(send);
    auto* payment_fields = new QFormLayout;
    recipient_ = field("paymentRecipient");
    recipient_->setMaxLength(113);
    amount_ = field("paymentAmount");
    fee_ = field("paymentFee");
    rate_ = field("paymentRate");
    amount_->setMaxLength(33);
    fee_->setMaxLength(33);
    rate_->setMaxLength(21);
    amount_->setPlaceholderText(QStringLiteral("e.g. 1.25000000"));
    fee_->setPlaceholderText(QStringLiteral("Explicit fee, e.g. 0.00001000"));
    rate_->setPlaceholderText(QStringLiteral("Integer rate, e.g. 1000"));
    payment_fields->addRow(QStringLiteral("Recipient address"), recipient_);
    payment_fields->addRow(QStringLiteral("Amount (coins)"), amount_);
    payment_fields->addRow(QStringLiteral("Fee (coins)"), fee_);
    payment_fields->addRow(QStringLiteral("Rate (atomic units per framed kB)"), rate_);
    send_layout->addLayout(payment_fields);
    fee_observe_ = button(QStringLiteral("Observe recent fees"), "feeObserve");
    fee_estimate_ = button(QStringLiteral("Estimate for block target…"), "feeEstimate");
    auto* fee_row = new QHBoxLayout;
    fee_row->addWidget(fee_observe_);
    fee_row->addWidget(fee_estimate_);
    fee_row->addStretch();
    send_layout->addLayout(fee_row);
    fee_state_ = plain_label(QStringLiteral("Choose an exact fee or an explicit rate. One framed kB is 1,000 bytes."));
    fee_state_->setObjectName(QStringLiteral("feeEvidence"));
    send_layout->addWidget(fee_state_);
    prepare_ = button(QStringLiteral("Prepare signed review…"), "paymentPrepare");
    prepare_rate_ = button(QStringLiteral("Prepare at rate…"), "paymentPrepareRate");
    prepare_economical_ = button(QStringLiteral("Economical selection…"), "paymentPrepareEconomical");
    auto* prepare_row = new QHBoxLayout;
    prepare_row->addWidget(prepare_);
    prepare_row->addWidget(prepare_rate_);
    prepare_row->addWidget(prepare_economical_);
    prepare_row->addStretch();
    send_layout->addLayout(prepare_row);
    auto* offline_row = new QHBoxLayout;
    offline_change_ = button(QStringLiteral("Reserve offline change…"), "offlineChange");
    offline_sign_ = button(QStringLiteral("Sign offline request…"), "offlineSign");
    offline_row->addWidget(offline_change_);
    offline_row->addWidget(offline_sign_);
    offline_row->addStretch();
    send_layout->addLayout(offline_row);
    review_text_ = new QPlainTextEdit;
    review_text_->setObjectName(QStringLiteral("paymentReview"));
    review_text_->setReadOnly(true);
    review_text_->setPlaceholderText(QStringLiteral("No signed payment prepared"));
    send_layout->addWidget(review_text_, 1);
    auto* payment_actions = new QHBoxLayout;
    export_ = button(QStringLiteral("Export signed file…"), "paymentExport");
    submit_ = button(QStringLiteral("Submit to node…"), "paymentSubmit");
    discard_ = button(QStringLiteral("Discard review"), "paymentDiscard");
    check_submission_ = button(QStringLiteral("Check submission"), "paymentCheck");
    for (auto* item : {export_, submit_, check_submission_, discard_}) payment_actions->addWidget(item);
    payment_actions->addStretch();
    send_layout->addLayout(payment_actions);
    send_layout->addWidget(plain_label(QStringLiteral(
        "Preparing a payment consumes a change index. Export does not reserve inputs. Submission acceptance is not confirmation. A lost acknowledgement requires checking the exact ID.")));
    tabs->addTab(send, QStringLiteral("Pay"));
    layout->addWidget(tabs, 1);
    status_ = plain_label(QStringLiteral("Choose a vault file and, for chain queries, a local data directory."));
    status_->setObjectName(QStringLiteral("walletStatus"));
    layout->addWidget(status_);

    connect(node_browse_, &QPushButton::clicked, this, [this] {
        const auto path = QFileDialog::getExistingDirectory(this,
            QStringLiteral("Choose local %1 directory").arg(profile_name(controller_.network())));
        if (!path.isEmpty()) node_path_->setText(path);
    });
    connect(node_open_, &QPushButton::clicked, this, [this] { action([&] {
        controller_.attach_node(native_path(node_path_->text()));
        status(QStringLiteral("Direct node connected."));
        refresh_views();
    }); });
    connect(rpc_open_, &QPushButton::clicked, this, [this] { action([&] {
        controller_.attach_rpc(native_path(node_path_->text()));
        status(QStringLiteral("Authenticated local RPC connected."));
        refresh_views();
    }); });
    connect(node_close_, &QPushButton::clicked, this, [this] { action([&] {
        controller_.detach_node();
        clear_views();
        status(QStringLiteral("Node disconnected."));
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
            status(controller_.submission_uncertain() ?
                QStringLiteral("Saved submission loaded. Connect to a node and check its status in Pay.") :
                QStringLiteral("Vault opened."));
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
    connect(rotate_, &QPushButton::clicked, this, [this] { action([&] { rotate_passphrase(); }); });
    connect(restore_, &QPushButton::clicked, this, [this] { action([&] { restore_vault(); }); });
    connect(watch_open_, &QPushButton::clicked, this, [this] { action([&] { open_watch_only(); }); });
    connect(watch_close_, &QPushButton::clicked, this, [this] { action([&] {
        controller_.close_watch_only();
        clear_views();
        status(QStringLiteral("Watch-only address set closed."));
    }); });
    connect(recovery_preview_, &QPushButton::clicked, this, [this] { action([&] { preview_recovery(); }); });
    connect(recovery_advance_, &QPushButton::clicked, this, [this] { action([&] { recover_counters(false); }); });
    connect(resume_issuance_, &QPushButton::clicked, this, [this] { action([&] { recover_counters(true); }); });
    connect(recovery_scan_, &QPushButton::clicked, this, [this] { action([&] { scan_recovery(); }); });
    connect(issued_page_, &QPushButton::clicked, this, [this] { action([&] { select_issued_page(); }); });
    connect(clear_page_, &QPushButton::clicked, this, [this] { action([&] {
        controller_.clear_issued_page();
        page_scope_.clear();
        refresh_views();
    }); });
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
        load_history(start, history_first_ - start, history_tip_);
    }); });
    connect(history_latest_, &QPushButton::clicked, this, [this] { action([&] {
        const auto selected = controller_.info();
        load_history(selected.tip_height >= HISTORY_BLOCKS ?
            selected.tip_height - HISTORY_BLOCKS + 1 : 1, HISTORY_BLOCKS, selected.tip);
    }); });
    connect(utxo_first_, &QPushButton::clicked, this, [this] { action([&] {
        show_utxos(controller_.utxos(UTXO_PAGE));
    }); });
    connect(utxo_next_, &QPushButton::clicked, this, [this] { action([&] {
        if (utxo_cursor_) show_utxos(controller_.utxos(UTXO_PAGE, utxo_cursor_));
    }); });
    connect(utxo_assess_, &QPushButton::clicked, this, [this] { action([&] {
        bool accepted = false;
        const auto current = QInputDialog::getText(this, QStringLiteral("Assess UTXOs"),
            QStringLiteral("Current rate (atomic units per framed kB)"), QLineEdit::Normal, {}, &accepted);
        if (!accepted) return;
        const auto future = QInputDialog::getText(this, QStringLiteral("Assess UTXOs"),
            QStringLiteral("Future rate (atomic units per framed kB)"), QLineEdit::Normal, {}, &accepted);
        if (!accepted) return;
        const EconomicalPaymentPolicy policy{integer_rate(current), integer_rate(future), MAX_MONEY, 0};
        const auto costs = wallet_fee_costs(policy);
        const auto page = controller_.utxos(UTXO_PAGE);
        utxo_costs_ = costs;
        utxo_fee_state_->setText(QStringLiteral("Current rate: %1 | Future rate: %2 | Marginal input fee: %3 | Dust below: %4 coins. Inspection only.")
            .arg(number(policy.rate_per_kb), number(policy.future_rate_per_kb),
                 money(costs.input_cost), money(costs.dust_threshold)));
        show_utxos(page);
    }); });
    connect(fee_observe_, &QPushButton::clicked, this, [this] { action([&] {
        try {
            const auto observation = controller_.observe_fees();
            fee_state_->setText(observation.rate_per_kb
                ? QStringLiteral("%1 coins per 1,000 framed bytes; %2 transactions across %3 sampled blocks. %4")
                    .arg(money(*observation.rate_per_kb), number(observation.transactions), number(observation.sample_blocks),
                         observation.status == FeeObservationStatus::low_sample ? QStringLiteral("Low sample.") : QStringLiteral("Historical only."))
                : QStringLiteral("No observed transaction fee data in recent selected blocks."));
        } catch (const BlockBodyUnavailable& missing) {
            fee_state_->setText(QStringLiteral("Fee observation is unavailable. The node is missing block %1.")
                .arg(digest(missing.id)));
        }
    }); });
    connect(fee_estimate_, &QPushButton::clicked, this, [this] { action([&] {
        bool ok = false;
        const auto target = QInputDialog::getInt(this, QStringLiteral("Confirmation target"),
            QStringLiteral("Number of blocks after local admission"), 6, 1,
            static_cast<int>(MAX_CONFIRMATION_FEE_TARGET), 1, &ok);
        if (!ok) return;
        const auto estimate = controller_.estimate_fee(static_cast<std::uint64_t>(target));
        QString result;
        switch (estimate.status) {
        case ConfirmationFeeStatus::estimated:
            if (!estimate.rate_per_kb) throw Error("Missing candidate fee rate");
            result = QStringLiteral("Candidate: %1 atomic units per 1,000 framed bytes (%2/%3 successes in candidate bucket, %4/%5 at this rate and above). Enter a rate explicitly to use it.")
                .arg(number(*estimate.rate_per_kb), number(estimate.sample_successes), number(estimate.sample_count),
                     number(estimate.tail_successes), number(estimate.tail_count));
            break;
        case ConfirmationFeeStatus::insufficient_samples:
            result = QStringLiteral("No estimate: insufficient samples or no passing rate bucket.");
            break;
        case ConfirmationFeeStatus::unknown_pending:
            result = QStringLiteral("No estimate: %1 pending transactions lack continuous admission evidence.")
                .arg(number(estimate.unknown_pending));
            break;
        case ConfirmationFeeStatus::unavailable:
            result = QStringLiteral("No estimate: local observation history is unavailable.");
            break;
        }
        fee_state_->setText(result + QStringLiteral("\nTarget: %1 blocks | Height: %2 | Mature observations: %3 | Timely: %4 | Immature: %5 | Removed: %6\nTip: %7\nLocal empirical evidence, not a confirmation guarantee.")
            .arg(number(estimate.target), number(estimate.tip_height), number(estimate.observations),
                 number(estimate.successes), number(estimate.immature), number(estimate.removed), digest(estimate.tip)));
    }); });
    connect(prepare_, &QPushButton::clicked, this, [this] { action([&] { prepare_payment(); }); });
    connect(prepare_rate_, &QPushButton::clicked, this, [this] { action([&] { prepare_rate_payment(); }); });
    connect(prepare_economical_, &QPushButton::clicked, this, [this] { action([&] { prepare_economical_payment(); }); });
    connect(offline_change_, &QPushButton::clicked, this, [this] { action([&] {
        if (!confirm(this, QStringLiteral("Reserve offline change"),
            QStringLiteral("Reserve a fresh change index for one independently prepared offline request?"))) return;
        if (passphrase(this, QStringLiteral("Reserve offline change"), false, [&](auto secret) {
            const auto entry = controller_.reserve_change(secret);
            status(QStringLiteral("Reserved change index %1: %2. Record both for offline signing.")
                .arg(number(entry.index), owner_address(entry.owner)));
        })) refresh_views();
    }); });
    connect(offline_sign_, &QPushButton::clicked, this, [this] { action([&] { prepare_offline(); }); });
    connect(pending_, &QTableWidget::itemSelectionChanged, this, [this] { update_controls(); });
    connect(replace_, &QPushButton::clicked, this, [this, tabs, send] { action([&] {
        prepare_replacement();
        if (controller_.has_review()) tabs->setCurrentWidget(send);
    }); });
    connect(export_, &QPushButton::clicked, this, [this] { action([&] { finish_payment(true); }); });
    connect(submit_, &QPushButton::clicked, this, [this] { action([&] { finish_payment(false); }); });
    connect(discard_, &QPushButton::clicked, this, [this] { action([&] {
        if (controller_.submission_uncertain()) {
            if (!confirm(this, QStringLiteral("Abandon unresolved payment review"),
                QStringLiteral("The transaction may already be in the pool or on chain. Export its signed bytes "
                    "and record its ID if you need to track it later. Remove the saved record?"))) return;
            controller_.forget_uncertain();
            status(QStringLiteral("Tracking abandoned; payment outcome remains unknown."));
        } else {
            controller_.discard();
            status(QStringLiteral("Payment review discarded. Its change index remains issued."));
        }
    }); });
    connect(check_submission_, &QPushButton::clicked, this, [this] { action([&] {
        const auto* review = controller_.review();
        if (!review) throw Error("No unresolved review");
        const auto id = review->txid;
        const auto result = controller_.check_submission(id);
        if (result.transaction.status == TransactionStatus::unknown) {
            const auto original = controller_.observe_replaced_payment();
            auto message = QStringLiteral("This node reports an unknown outcome.");
            if (result.inputs == PaymentInputState::missing)
                message = QStringLiteral("At least one input is missing from the selected chain's unspent outputs.");
            else if (result.inputs == PaymentInputState::reserved)
                message = QStringLiteral("Another payment in this node's pending pool uses at least one input.");
            else if (result.inputs == PaymentInputState::present)
                message = QStringLiteral("The payment is unknown here. Its inputs are unspent and unreserved at this node.");
            if (original && original->tip == result.transaction.tip) {
                const auto state = original->status == TransactionStatus::confirmed ? QStringLiteral("confirmed")
                    : original->status == TransactionStatus::pending ? QStringLiteral("pending") : QStringLiteral("unknown");
                message += QStringLiteral(" Original payment: %1.").arg(state);
            }
            status(message + QStringLiteral(" The signed transaction remains saved."));
        } else {
            status(QStringLiteral("Exact transaction %1 observed: %2").arg(
                digest(id), result.transaction.status == TransactionStatus::confirmed ?
                QStringLiteral("confirmed") : QStringLiteral("pending")) +
                (controller_.submission_uncertain() ?
                    QStringLiteral(". Advance recovery counts to retain the saved issuance bounds, then check again.") :
                    QString{}));
            refresh_views();
        }
    }); });
    clear_views();
    update_controls();
}

void WalletWindow::status(const QString& message) { status_->setText(message); }

QString WalletWindow::owner_address(const Hash& owner) const {
    return format_owner(owner, controller_.network());
}

void WalletWindow::action(const std::function<void()>& perform) {
    try { perform(); }
    catch (const std::exception& error) {
        status(QStringLiteral("Error: %1").arg(QString::fromUtf8(error.what())));
        clear_views();
    }
    update_controls();
}

void WalletWindow::clear_views() {
    balance_->setText(controller_.has_subject() && !controller_.has_public_view()
        ? QStringLiteral("Large vault: select an issued page. Whole-wallet balance, history and UTXO views are not available.")
        : QStringLiteral("Balance unavailable; connect a node and open a vault or watch set, then refresh."));
    history_->setRowCount(0);
    pending_->setRowCount(0);
    utxos_->setRowCount(0);
    history_range_->setText(QStringLiteral("No confirmed history page"));
    history_first_ = 1;
    history_tip_.reset();
    utxo_cursor_.reset();
    fee_state_->setText(QStringLiteral("Choose an exact fee or an explicit rate. Historical observations do not predict confirmation."));
}

void WalletWindow::update_controls() {
    const bool node = controller_.has_node(), vault = controller_.has_vault();
    const bool watch = controller_.has_watch_only(), subject = controller_.has_subject();
    const auto* payment = controller_.review();
    const bool ready = node && controller_.has_public_view(), review = payment != nullptr;
    const bool uncertain = controller_.submission_uncertain();
    const bool suspended = vault && controller_.state().issuance_suspended;
    node_path_->setReadOnly(node);
    node_browse_->setEnabled(!node);
    node_open_->setEnabled(!node && (!review || uncertain));
    rpc_open_->setEnabled(!node && (!review || uncertain));
    node_close_->setEnabled(node);
    node_state_->setText(node ? (controller_.uses_rpc() ?
        QStringLiteral("Connected through authenticated local RPC; no directory lock held by the wallet.") :
        QStringLiteral("Connected exclusively to the local node directory."))
                              : QStringLiteral("Local node disconnected."));
    vault_path_->setReadOnly(subject);
    for (auto* item : {vault_browse_, vault_open_, vault_create_, restore_, watch_open_}) item->setEnabled(!subject);
    vault_close_->setEnabled(vault);
    watch_close_->setEnabled(watch);
    recovery_preview_->setEnabled(vault && (!review || uncertain));
    recovery_advance_->setEnabled(vault && (!review || uncertain));
    resume_issuance_->setVisible(suspended);
    resume_issuance_->setEnabled(suspended && !review);
    recovery_scan_->setEnabled(vault && node && (!review || uncertain));
    issued_page_->setEnabled(vault && controller_.owner_count() != 0 && !review);
    clear_page_->setEnabled(controller_.has_issued_page() && !review);
    backup_->setEnabled(vault);
    rotate_->setEnabled(vault && (!review || uncertain));
    receive_->setEnabled(vault && !suspended && !review && controller_.state().receive_count < MAX_HD_WALLET_COUNT);
    if (!controller_.has_issued_page()) page_scope_.clear();
    vault_state_->setText(vault
        ? QStringLiteral("%1 receiving | %2 change addresses. %3%4%5")
            .arg(number(controller_.state().receive_count), number(controller_.state().change_count),
                 controller_.has_issued_page() ? page_scope_ :
                    (controller_.has_full_view() ? QStringLiteral("All issued owners in public view.") :
                        QStringLiteral("Select an issued page for public views; no full-vault totals.")),
                 controller_.uses_rpc() && controller_.owner_count() >= MAX_LOCAL_RPC_PAYMENT_OWNERS ?
                    QStringLiteral(" RPC payments need room for fresh change within 1024 owners; use Direct mode.") : QString{},
                 suspended ? QStringLiteral(" Issuance and signing are suspended.") : QString{})
        : (watch ? QStringLiteral("Watch-only: %1 explicit addresses; no signing keys.").arg(number(controller_.owner_count()))
                 : QStringLiteral("No vault open.")));
    if (!vault) receive_address_->clear();
    for (auto* item : {refresh_, history_latest_, utxo_first_, utxo_assess_}) item->setEnabled(ready);
    history_older_->setEnabled(ready && history_first_ > 1);
    utxo_next_->setEnabled(ready && utxo_cursor_.has_value());
    fee_observe_->setEnabled(node);
    fee_estimate_->setEnabled(node);
    for (auto* item : {recipient_, amount_, fee_}) item->setEnabled(vault && !suspended && !review);
    prepare_->setEnabled(controller_.can_prepare());
    rate_->setEnabled(controller_.can_prepare());
    prepare_rate_->setEnabled(controller_.can_prepare());
    prepare_economical_->setEnabled(controller_.can_prepare());
    const auto* pending_id = pending_->currentRow() >= 0 ? pending_->item(pending_->currentRow(), 0) : nullptr;
    replace_->setEnabled(controller_.can_prepare_replacement() && pending_id && pending_id->isSelected() &&
                         pending_id->data(Qt::UserRole).toBool());
    offline_change_->setEnabled(!node && vault && !suspended && !review &&
                                controller_.state().change_count < MAX_HD_WALLET_COUNT);
    offline_sign_->setEnabled(!node && vault && !suspended && !review && controller_.state().change_count != 0);
    export_->setEnabled(review);
    submit_->setEnabled(review && node && !uncertain && !payment->offline);
    const auto minimum = controller_.minimum_recovery_counts();
    const bool missing_reservation = uncertain && controller_.state() != minimum;
    discard_->setEnabled(review && !missing_reservation);
    check_submission_->setEnabled(node && uncertain);
    discard_->setText(uncertain ? QStringLiteral("Abandon tracking…") : QStringLiteral("Discard review"));
    auto description = payment ? review_description(*payment, controller_.network()) : QString{};
    if (payment && !payment->policy_inputs.empty())
        description += QStringLiteral("\n\nSelected authenticated inputs:\n") + input_description(*payment, controller_.network());
    if (uncertain)
        description += QStringLiteral("\n\nThe signed transaction is saved. Check its status before paying again.");
    if (missing_reservation)
        description += QStringLiteral("\n\nThis vault predates the saved issuance bounds. Advance recovery counts "
            "to at least %1 receiving and %2 change addresses before removing the record. "
            "Account for all other issued addresses separately.")
            .arg(number(minimum.receive_count), number(minimum.change_count));
    if (description != review_text_->toPlainText()) review_text_->setPlainText(description);
}

void WalletWindow::refresh_views() {
    clear_views();
    if (!controller_.has_node() || !controller_.has_public_view()) return;
    const auto balance = controller_.balance();
    std::optional<HistoryPage> history;
    std::optional<Hash> unavailable;
    try {
        history = controller_.history(balance.tip_height >= HISTORY_BLOCKS
            ? balance.tip_height - HISTORY_BLOCKS + 1 : 1, HISTORY_BLOCKS, balance.tip);
    } catch (const BlockBodyUnavailable& missing) {
        unavailable = missing.id;
    }
    const auto pending = controller_.pending();
    const auto coins = controller_.utxos(UTXO_PAGE);
    if ((history && history->tip != balance.tip) || pending.tip != balance.tip || coins.tip != balance.tip)
        throw Error("Selected tip changed during refresh; refresh again");
    balance_->setText(QStringLiteral("%1\nConfirmed: %2 coins\nMature next block: %3 coins\nSelected height: %4\nTip: %5")
        .arg(controller_.has_issued_page() ? page_scope_ :
                (controller_.has_watch_only() ? QStringLiteral("Explicit watch-only set") : QStringLiteral("All issued owners")),
             money(balance.confirmed), money(balance.mature_next_block), number(balance.tip_height), digest(balance.tip)));
    if (history) show_history(*history);
    else show_unavailable_history(*unavailable);
    show_pending(pending);
    show_utxos(coins);
}

void WalletWindow::load_history(std::uint64_t first, std::uint64_t count, std::optional<Hash> tip) {
    try {
        show_history(controller_.history(first, count, tip));
    } catch (const BlockBodyUnavailable& missing) {
        show_unavailable_history(missing.id);
    }
}

void WalletWindow::show_unavailable_history(const Hash& id) {
    history_->setRowCount(0);
    history_range_->setText(QStringLiteral("Confirmed history is unavailable. The node is missing block %1.")
        .arg(digest(id)));
}

void WalletWindow::show_history(const HistoryPage& page) {
    history_first_ = page.first_height;
    history_tip_ = page.tip;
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
        pending_->item(static_cast<int>(i), 0)->setData(Qt::UserRole, entry.spent != 0);
    }
}

void WalletWindow::show_utxos(const WatchUtxoPage& page) {
    utxo_cursor_ = page.cursor;
    utxos_->setRowCount(static_cast<int>(page.entries.size()));
    for (std::size_t i = 0; i < page.entries.size(); ++i) {
        const auto& entry = page.entries[i];
        const auto economics = utxo_costs_ ? std::optional(wallet_coin_economics(entry.amount, *utxo_costs_))
                                           : std::nullopt;
        cells(utxos_, static_cast<int>(i), {digest(entry.key.point.txid), number(entry.key.point.index),
            owner_address(entry.key.owner), money(entry.amount), number(entry.height), yes_no(entry.coinbase),
            yes_no(entry.mature_next_block), yes_no(entry.reserved),
            economics ? money(economics->effective_value) : QStringLiteral("—"),
            economics ? yes_no(economics->dust_at_future_rate) : QStringLiteral("—"),
            economics ? yes_no(economics->economical_now && entry.mature_next_block && !entry.reserved) : QStringLiteral("—")});
    }
}

void WalletWindow::prepare_payment() {
    if (recipient_->text().size() > 112 || amount_->text().size() > 32 || fee_->text().size() > 32)
        throw Error("Recipient or amount text exceeds the supported length");
    const auto recipient = parse_address(recipient_->text().toStdString(), controller_.network());
    const auto amount = parse_amount(amount_->text().toStdString());
    const auto fee = parse_amount(fee_->text().toStdString());
    if (amount == 0 || fee > MAX_MONEY - amount) throw Error("Invalid payment amount or fee");
    if (!confirm(this, QStringLiteral("Prepare a signed %1 payment").arg(profile_name(controller_.network())),
        QStringLiteral("Recipient: %1\nAmount: %2\nFee: %3\n\n"
                       "Reserve a new change address and sign for review? Nothing will be queued or exported yet.")
            .arg(owner_address(recipient), money(amount), money(fee)))) return;
    if (passphrase(this, QStringLiteral("Sign payment for review"), false, [&](auto secret) {
        controller_.prepare(recipient, amount, fee, secret);
    })) {
        status(QStringLiteral("Signed review ready. Nothing has been queued or exported."));
        refresh_views();
    }
}

void WalletWindow::prepare_rate_payment() {
    if (recipient_->text().size() > 112 || amount_->text().size() > 32)
        throw Error("Recipient or amount text exceeds the supported length");
    const auto recipient = parse_address(recipient_->text().toStdString(), controller_.network());
    const auto amount = parse_amount(amount_->text().toStdString());
    const auto rate = integer_rate(rate_->text());
    if (amount == 0 || quote_fee(1, 1, rate).fee > MAX_MONEY - amount)
        throw Error("Invalid payment amount or fee rate");
    if (!confirm(this, QStringLiteral("Prepare a rate-based payment"),
        QStringLiteral("Recipient: %1\nAmount: %2\nRate: %3 atomic units per 1,000 framed bytes\n\n"
                       "Reserve a fresh change address and prepare an unsigned quote? You will review the exact fee before signing.")
            .arg(owner_address(recipient), money(amount), number(rate)))) return;
    if (passphrase(this, QStringLiteral("Prepare rate quote"), false, [&](auto secret) {
        const auto review = controller_.prepare_at_rate(recipient, amount, rate, secret,
            [&](const PaymentReview& quote) {
                return confirm(this, QStringLiteral("Authorize exact fee and transaction"),
                    review_description(quote, controller_.network()) +
                    QStringLiteral("\n\nSign this exact transaction locally? Nothing will be queued or exported."));
            });
        status(review ? QStringLiteral("Signed review ready. Nothing has been queued or exported.") :
            QStringLiteral("Quote declined. The reserved change index remains consumed; nothing was signed."));
    })) refresh_views();
}

void WalletWindow::prepare_economical_payment() {
    if (recipient_->text().size() > 112 || amount_->text().size() > 32)
        throw Error("Recipient or amount text exceeds the supported length");
    const auto recipient = parse_address(recipient_->text().toStdString(), controller_.network());
    const auto amount = parse_amount(amount_->text().toStdString());
    const auto rate = integer_rate(rate_->text());
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Economical selection policy"));
    auto* form = new QFormLayout(&dialog);
    auto* future = field("policyFutureRate");
    auto* maximum_fee = field("policyMaxFee");
    auto* maximum_extra = field("policyMaxExcess");
    auto* inputs = field("policyMaxInputs");
    future->setMaxLength(21);
    maximum_fee->setMaxLength(33);
    maximum_extra->setMaxLength(33);
    inputs->setMaxLength(4);
    maximum_extra->setText(QStringLiteral("0"));
    inputs->setText(number(MAX_INPUTS));
    auto* consolidate = new QCheckBox(QStringLiteral("Prefer consolidation when the future rate is higher"));
    consolidate->setObjectName(QStringLiteral("policyConsolidate"));
    form->addRow(plain_label(QStringLiteral("Recipient: %1\nAmount: %2\nCurrent rate: %3 atomic units per framed kB")
        .arg(owner_address(recipient), money(amount), number(rate))));
    form->addRow(QStringLiteral("Future rate (atomic units per kB)"), future);
    form->addRow(QStringLiteral("Maximum total fee (coins)"), maximum_fee);
    form->addRow(QStringLiteral("Maximum extra fee if no change (coins)"), maximum_extra);
    form->addRow(QStringLiteral("Maximum inputs (1–128)"), inputs);
    form->addRow(consolidate);
    form->addRow(plain_label(QStringLiteral("Zero extra fee requires an exact rate. Outputs below the modeled dust threshold are refused. Review the exact fee and change before signing.")));
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    form->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    if (dialog.exec() != QDialog::Accepted) return;
    if (maximum_fee->text().size() > 32 || maximum_extra->text().size() > 32 || inputs->text().size() > 3)
        throw Error("Economical policy field exceeds the supported length");
    const auto input_limit = integer_rate(inputs->text());
    if (input_limit == 0 || input_limit > MAX_INPUTS) throw Error("Invalid policy input limit");
    const EconomicalPaymentPolicy policy{rate, integer_rate(future->text()),
        parse_amount(maximum_fee->text().toStdString()), parse_amount(maximum_extra->text().toStdString()),
        static_cast<std::size_t>(input_limit), consolidate->isChecked()};
    const auto costs = wallet_fee_costs(policy);
    if (amount == 0 || amount < costs.dust_threshold || quote_fee(1, 1, rate).fee > policy.max_fee)
        throw Error("Payment amount is dust or exceeds the fee cap");
    if (passphrase(this, QStringLiteral("Prepare economical quote"), false, [&](auto secret) {
        const auto review = controller_.prepare_economical(recipient, amount, policy, secret,
            [&](const PaymentReview& quote) {
                return confirm_policy(this, quote, controller_.network());
            });
        status(review ? QStringLiteral("Signed review ready. Nothing has been queued or exported.") :
            QStringLiteral("Quote declined. The reserved change index remains consumed; nothing was signed."));
    })) refresh_views();
}

void WalletWindow::prepare_replacement() {
    const auto* selected = pending_->item(pending_->currentRow(), 0);
    if (!controller_.can_prepare_replacement() || !selected || !selected->isSelected() ||
        !selected->data(Qt::UserRole).toBool()) throw Error("Select an outgoing pending payment");
    const auto original = hash_from_hex(selected->text().toStdString());
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Prepare fee bump"));
    auto* layout = new QFormLayout(&dialog);
    auto* recipient = field("bumpRecipient");
    auto* amount = field("bumpAmount");
    auto* fee = field("bumpFee");
    auto* index = new QSpinBox;
    index->setObjectName(QStringLiteral("bumpChangeIndex"));
    index->setRange(0, static_cast<int>(controller_.state().change_count - 1));
    recipient->setMaxLength(113);
    amount->setMaxLength(33);
    fee->setMaxLength(33);
    layout->addRow(QStringLiteral("Original payment ID"), plain_label(digest(original)));
    layout->addRow(QStringLiteral("Original recipient"), recipient);
    layout->addRow(QStringLiteral("Original amount"), amount);
    layout->addRow(QStringLiteral("Original change index"), index);
    layout->addRow(QStringLiteral("New total fee (coins)"), fee);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(QStringLiteral("Review fee"));
    layout->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    if (dialog.exec() != QDialog::Accepted) return;
    if (recipient->text().size() > 112 || amount->text().size() > 32 || fee->text().size() > 32)
        throw Error("Recipient or amount text exceeds the supported length");
    const auto owner = parse_address(recipient->text().toStdString(), controller_.network());
    const auto value = parse_amount(amount->text().toStdString());
    const auto new_fee = parse_amount(fee->text().toStdString());
    passphrase(this, QStringLiteral("Unlock vault for fee replacement"), false, [&](auto secret) {
        const auto review = controller_.prepare_replacement(original, static_cast<std::uint32_t>(index->value()),
            owner, value, new_fee, secret, [&](const PaymentReview& quote) {
                return confirm(this, QStringLiteral("Review fee replacement"),
                    review_description(quote, controller_.network()) +
                    QStringLiteral("\n\nSign this replacement for review?"));
            });
        status(review ? QStringLiteral("Signed replacement ready for submission or export.")
                      : QStringLiteral("Fee replacement declined."));
    });
}

void WalletWindow::finish_payment(bool export_file) {
    const auto* current = controller_.review();
    if (!current) throw Error("No signed payment review");
    const auto review = *current;
    QString destination;
    if (export_file) {
        destination = QFileDialog::getSaveFileName(this, QStringLiteral("Export signed transaction to a new file"));
        if (destination.isEmpty()) return;
    }
    const bool uncertain = controller_.submission_uncertain();
    const auto title = export_file ? QStringLiteral("Confirm signed file export") :
        review.replaced ? QStringLiteral("Confirm fee replacement") : QStringLiteral("Confirm node submission");
    if (!confirm(this, title,
        review_description(review, controller_.network()) + (export_file
            ? (uncertain ? QStringLiteral("\n\nSave these exact signed bytes for reconciliation? This does not establish whether the node accepted them.")
                         : QStringLiteral("\n\nExport this exact transaction? Inputs will not be reserved."))
            : (review.replaced ? QStringLiteral("\n\nReplace the original pending payment on the connected node?")
                               : QStringLiteral("\n\nSubmit this exact transaction to the connected node?"))))) return;
    const auto id = review.txid;
    if (export_file) {
        controller_.export_payment(id, native_path(destination));
        status((uncertain ? QStringLiteral("Unresolved transaction copied: %1. Outcome remains unknown.")
                          : QStringLiteral("Signed transaction exported: %1")).arg(digest(id)));
    } else {
        const auto submitted = controller_.submit(id);
        status(QStringLiteral("Accepted by connected node: %1. Not yet confirmed.").arg(digest(submitted)));
    }
    refresh_views();
}

void WalletWindow::prepare_offline() {
    if (recipient_->text().size() > 112 || amount_->text().size() > 32 || fee_->text().size() > 32)
        throw Error("Recipient or amount text exceeds the supported length");
    const auto recipient = parse_address(recipient_->text().toStdString(), controller_.network());
    const auto amount = parse_amount(amount_->text().toStdString());
    const auto fee = parse_amount(fee_->text().toStdString());
    if (amount == 0 || fee > MAX_MONEY - amount) throw Error("Invalid payment amount or fee");
    const auto file = QFileDialog::getOpenFileName(this, QStringLiteral("Select unsigned multi-owner request"));
    if (file.isEmpty()) return;
    const auto request = decode_payment_request(read_file(native_path(file), MAX_PAYMENT_REQUEST_BYTES),
                                                controller_.network());
    const auto checked = inspect_payment_request(request, controller_.network());
    bool accepted = false;
    const auto id_text = QInputDialog::getText(this, QStringLiteral("Independently reviewed transaction ID"),
        QStringLiteral("Enter the exact reviewed transaction ID (96 hex characters). Do not copy it blindly from an untrusted request."),
        QLineEdit::Normal, {}, &accepted);
    if (!accepted) return;
    const auto expected = hash_from_hex(id_text.toStdString());
    if (expected != checked.txid) throw Error("Request transaction ID differs from the independently reviewed ID");
    const auto index = QInputDialog::getInt(this, QStringLiteral("Reserved change index"),
        QStringLiteral("Fresh change index recorded before request preparation"), 0, 0,
        static_cast<int>(controller_.state().change_count - 1), 1, &accepted);
    if (!accepted) return;
    if (!confirm(this, QStringLiteral("Authorize offline signature"),
        QStringLiteral("Recipient: %1\nAmount: %2\nFee: %3\nChange: %4\nTransaction ID: %5\n"
                       "The parent contents authenticate amounts, but do not establish unspent status. Sign only this intent with the reserved change index?")
            .arg(owner_address(recipient), money(amount), money(fee), money(checked.change), digest(expected)))) return;
    if (passphrase(this, QStringLiteral("Sign offline request"), false, [&](auto secret) {
        controller_.prepare_offline(request, expected, static_cast<std::uint32_t>(index),
                                    recipient, amount, fee, secret);
    })) status(QStringLiteral("Offline signed review ready. Export the exact transaction for independent node validation."));
}

void WalletWindow::open_watch_only() {
    bool accepted = false;
    const auto input = QInputDialog::getMultiLineText(this, QStringLiteral("Explicit watch-only addresses"),
        QStringLiteral("Enter 1 to 256 distinct %1 addresses, separated by whitespace.")
            .arg(profile_name(controller_.network())),
        {}, &accepted);
    if (!accepted) return;
    if (input.size() > 32768) throw Error("Watch address list exceeds size limit");
    const auto tokens = input.split(QRegularExpression(QStringLiteral("\\s+")), Qt::SkipEmptyParts);
    if (tokens.empty() || tokens.size() > static_cast<qsizetype>(MAX_WATCH_OWNERS))
        throw Error("Watch-only set requires 1..256 addresses");
    std::vector<Hash> hashes;
    hashes.reserve(static_cast<std::size_t>(tokens.size()));
    for (const auto& token : tokens) {
        if (token.size() > 112) throw Error("Invalid watch-only address length");
        hashes.push_back(parse_address(token.toStdString(), controller_.network()));
    }
    controller_.open_watch_only(WatchOwners(hashes));
    status(QStringLiteral("Watch-only address set opened. No private keys are available."));
    refresh_views();
}

void WalletWindow::preview_recovery() {
    bool accepted = false;
    const auto purpose = QInputDialog::getItem(this, QStringLiteral("Recovery preview"),
        QStringLiteral("Derivation purpose"), {QStringLiteral("Receive"), QStringLiteral("Change")}, 0, false, &accepted);
    if (!accepted) return;
    const auto start = QInputDialog::getInt(this, QStringLiteral("Recovery preview"),
        QStringLiteral("First index"), 0, 0, static_cast<int>(MAX_HD_WALLET_COUNT - 1), 1, &accepted);
    if (!accepted) return;
    const auto count = QInputDialog::getInt(this, QStringLiteral("Recovery preview"),
        QStringLiteral("Number of addresses"), 16, 1,
        std::min(static_cast<int>(MAX_HD_EXPORT_PAGE), static_cast<int>(MAX_HD_WALLET_COUNT) - start), 1, &accepted);
    if (!accepted) return;
    std::vector<HdWalletAddress> entries;
    if (!passphrase(this, QStringLiteral("Unlock for recovery preview"), false, [&](auto secret) {
        entries = controller_.recovery_owners(purpose == QStringLiteral("Receive") ?
            WalletPurpose::receive : WalletPurpose::change, static_cast<std::uint32_t>(start),
            static_cast<std::uint32_t>(count), secret);
    })) return;
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Recovery preview — not issued addresses"));
    dialog.resize(850, 480);
    auto* layout = new QVBoxLayout(&dialog);
    layout->addWidget(plain_label(QStringLiteral(
        "These are public candidate addresses. A balance of zero cannot show whether an address was issued or spent. "
        "Establish safe next indices independently before advancing counters.")));
    auto* text = new QPlainTextEdit;
    text->setReadOnly(true);
    QStringList lines;
    std::vector<Hash> hashes;
    for (const auto& entry : entries) {
        lines.push_back(QStringLiteral("%1  %2").arg(number(entry.index), owner_address(entry.owner)));
        hashes.push_back(entry.owner);
    }
    text->setPlainText(lines.join(QChar('\n')));
    layout->addWidget(text);
    if (controller_.has_node()) {
        const auto balance = controller_.inspect_owners(WatchOwners(hashes));
        layout->addWidget(plain_label(QStringLiteral("Candidate-set confirmed balance: %1 at selected height %2")
            .arg(money(balance.confirmed), number(balance.tip_height))));
    }
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    dialog.exec();
}

void WalletWindow::recover_counters(bool resume) {
    const auto minimum = controller_.minimum_recovery_counts();
    const auto title = resume ? QStringLiteral("Resume issuance") : QStringLiteral("Advance recovery counts");
    bool accepted = false;
    const auto receive = QInputDialog::getInt(this, title,
        QStringLiteral("Independently established next receive index"), static_cast<int>(minimum.receive_count),
        static_cast<int>(minimum.receive_count), static_cast<int>(MAX_HD_WALLET_COUNT), 1, &accepted);
    if (!accepted) return;
    const auto change = QInputDialog::getInt(this, title,
        QStringLiteral("Independently established next change index"), static_cast<int>(minimum.change_count),
        static_cast<int>(minimum.change_count), static_cast<int>(MAX_HD_WALLET_COUNT), 1, &accepted);
    if (!accepted) return;
    const auto message = resume ?
        QStringLiteral("Resume at receive %1 and change %2? Confirm that your records account for all previously "
                       "issued addresses, including unfunded ones, and that you have retired every other issuing copy.") :
        QStringLiteral("Advance to receive %1 and change %2? Counters cannot be decreased.");
    if (!confirm(this, title, message.arg(receive).arg(change))) return;
    if (passphrase(this, title, false, [&](auto secret) {
        const HdWalletState counts{static_cast<std::uint32_t>(receive), static_cast<std::uint32_t>(change)};
        if (resume) controller_.resume_issuance(counts, secret);
        else controller_.advance_recovery(counts, secret);
    })) {
        status(resume ? QStringLiteral("Issuance and signing resumed.") :
                        QStringLiteral("Recovery counters advanced."));
        refresh_views();
    }
}

void WalletWindow::select_issued_page() {
    bool accepted = false;
    QStringList purposes;
    const auto state = controller_.state();
    if (state.receive_count != 0) purposes.push_back(QStringLiteral("Receive"));
    if (state.change_count != 0) purposes.push_back(QStringLiteral("Change"));
    const auto purpose_text = QInputDialog::getItem(this, QStringLiteral("Inspect issued page"),
        QStringLiteral("Branch"), purposes, 0, false, &accepted);
    if (!accepted) return;
    const auto purpose = purpose_text == QStringLiteral("Receive") ? WalletPurpose::receive : WalletPurpose::change;
    const auto limit = purpose == WalletPurpose::receive ? state.receive_count : state.change_count;
    const auto start = QInputDialog::getInt(this, QStringLiteral("Inspect issued page"),
        QStringLiteral("First issued index"), 0, 0, static_cast<int>(limit - 1), 1, &accepted);
    if (!accepted) return;
    const auto maximum = std::min(static_cast<int>(MAX_HD_EXPORT_PAGE), static_cast<int>(limit) - start);
    const auto count = QInputDialog::getInt(this, QStringLiteral("Inspect issued page"),
        QStringLiteral("Number of issued addresses"), maximum, 1, maximum, 1, &accepted);
    if (!accepted) return;
    if (passphrase(this, QStringLiteral("Unlock issued owner page"), false, [&](auto secret) {
        controller_.select_issued_page(purpose, static_cast<std::uint32_t>(start),
            static_cast<std::uint32_t>(count), secret);
    })) {
        page_scope_ = QStringLiteral("PAGE ONLY: %1 indices %2–%3 (%4 owners); not a wallet total.")
            .arg(purpose_text, number(static_cast<std::uint64_t>(start)),
                 number(static_cast<std::uint64_t>(start + count - 1)), number(static_cast<std::uint64_t>(count)));
        status(page_scope_);
        refresh_views();
    }
}

void WalletWindow::scan_recovery() {
    // The backend supports larger explicit ranges. Bound each synchronous GUI
    // scan and retain only a small sample of observed addresses for display.
    constexpr int max_scan_owners = 4096;
    constexpr std::size_t max_display = 128;
    bool accepted = false;
    const auto state = controller_.state();
    const auto receive = QInputDialog::getInt(this, QStringLiteral("Confirmed recovery scan"),
        QStringLiteral("Scan receive indices [0, bound)"), static_cast<int>(std::min<std::uint32_t>(
            state.receive_count, max_scan_owners)), 0, max_scan_owners, 1, &accepted);
    if (!accepted) return;
    const auto change = QInputDialog::getInt(this, QStringLiteral("Confirmed recovery scan"),
        QStringLiteral("Scan change indices [0, bound); at most 4096 combined"),
        static_cast<int>(std::min<std::uint32_t>(state.change_count, static_cast<std::uint32_t>(max_scan_owners - receive))),
        0, max_scan_owners - receive, 1, &accepted);
    if (!accepted || (receive == 0 && change == 0)) return;
    if (!confirm(this, QStringLiteral("Scan selected confirmed chain"),
        QStringLiteral("Scan these explicit ranges against all selected blocks, including spent outputs. "
                       "This may take considerable time. It cannot prove that never-funded addresses were unused "
                       "and will not change the vault's issuance counters. Continue?"))) return;
    HdRecoveryScan result{};
    std::size_t observed = 0, spent_only = 0;
    Amount confirmed = 0, mature = 0;
    QStringList sample;
    if (!passphrase(this, QStringLiteral("Unlock for confirmed recovery scan"), false, [&](auto secret) {
        result = controller_.scan_recovery({static_cast<std::uint32_t>(receive), static_cast<std::uint32_t>(change)},
            secret, [&](const HdRecoveryPage& page) {
                for (const auto& entry : page.addresses) {
                    if (!entry.first_received_height) continue;
                    ++observed;
                    if (entry.confirmed == 0) ++spent_only;
                    if (entry.confirmed > MAX_MONEY - confirmed || entry.mature_next_block > MAX_MONEY - mature)
                        throw Error("Recovery totals exceed money range");
                    confirmed += entry.confirmed;
                    mature += entry.mature_next_block;
                    if (static_cast<std::size_t>(sample.size()) < max_display)
                        sample.push_back(QStringLiteral("%1 %2 | first receipt %3 | confirmed %4 | mature %5\n%6")
                            .arg(entry.address.purpose == WalletPurpose::receive ? QStringLiteral("Receive") : QStringLiteral("Change"),
                                 number(entry.address.index), number(*entry.first_received_height), money(entry.confirmed),
                                 money(entry.mature_next_block), owner_address(entry.address.owner)));
                }
            });
    })) return;
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("Completed confirmed recovery scan"));
    dialog.resize(850, 540);
    auto* layout = new QVBoxLayout(&dialog);
    layout->addWidget(plain_label(QStringLiteral(
        "Selected height %1 | tip %2\nScanned exclusive bounds: receive %3, change %4\n"
        "Observed next indices: receive %5, change %6\nAuthenticated starting counters: receive %7, change %8")
        .arg(number(result.tip_height), digest(result.tip), number(result.scanned.receive_count),
             number(result.scanned.change_count), number(result.observed.receive_count), number(result.observed.change_count),
             number(result.issued_at_start.receive_count), number(result.issued_at_start.change_count))));
    layout->addWidget(plain_label(QStringLiteral(
        "%1 historically funded addresses; %2 now have zero confirmed balance.\n"
        "Scanned-range confirmed %3 | mature %4. Showing up to 128 historically funded addresses. "
        "These are scanned-range results, not proof of complete recovery. Counters are unchanged.")
        .arg(number(observed), number(spent_only), money(confirmed), money(mature))));
    auto* text = new QPlainTextEdit;
    text->setReadOnly(true);
    text->setPlainText(sample.join(QStringLiteral("\n\n")));
    layout->addWidget(text);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    layout->addWidget(buttons);
    dialog.exec();
}

void WalletWindow::rotate_passphrase() {
    if (!confirm(this, QStringLiteral("Change the vault passphrase"),
        QStringLiteral("This changes the passphrase for the open vault file. "
                       "Existing backups keep the passphrase they were created with. Continue?"))) return;
    passphrase(this, QStringLiteral("Current vault passphrase"), false, [&](auto current) {
        if (passphrase(this, QStringLiteral("New vault passphrase"), true, [&](auto replacement) {
            controller_.rotate_passphrase(current, replacement);
        })) {
            status(QStringLiteral("Vault passphrase changed."));
            refresh_views();
        }
    });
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
            status(controller_.state().issuance_suspended ?
                QStringLiteral("Backup restored with issuance and signing suspended.") :
                QStringLiteral("Backup restored. Verify issuance counts before using older snapshots."));
            refresh_views();
        }
    });
}
} // namespace cupid::qt_wallet
