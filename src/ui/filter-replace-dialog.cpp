#include "filter-replace-dialog.h"
#include "ui_filter-replace-dialog.h"
#include <QLayout>
#include <QStringList>

FilterReplaceDialog::FilterReplaceDialog(QWidget *parent, transcription_filter_data *ctx_)
	: QDialog(parent),
	  ui(new Ui::FilterReplaceDialog),
	  validation_status(new QLabel(this))
{
	ui->setupUi(this);

	// Snapshot once; the dialog never mutates the inference thread's rule vector.
	localvocal::SuppressionRules saved;
	{
		std::lock_guard<std::mutex> lock(ctx_->settings_mutex);
		saved = ctx_->filter_words_replace;
	}
	ui->tableWidget->setRowCount(static_cast<int>(saved.size()));
	for (std::size_t i = 0; i < saved.size(); ++i) {
		const std::string &key = std::get<0>(saved[i]);
		const std::string &value = std::get<1>(saved[i]);
		ui->tableWidget->setItem((int)i, 0,
					 new QTableWidgetItem(QString::fromStdString(key)));
		ui->tableWidget->setItem((int)i, 1,
					 new QTableWidgetItem(QString::fromStdString(value)));
	}

	// connect toolButton_add
	connect(ui->toolButton_add, &QToolButton::clicked, this, &FilterReplaceDialog::addFilter);
	// connect toolButton_remove
	connect(ui->toolButton_remove, &QToolButton::clicked, this,
		&FilterReplaceDialog::removeFilter);
	validation_status->setWordWrap(true);
	layout()->addWidget(validation_status);
	connect(ui->tableWidget, &QTableWidget::itemChanged, this,
		[this](QTableWidgetItem *) { validateRules(); });
	// connect toolButton_addPrepopulatedFilter
	connect(ui->toolButton_addPrepopulatedFilter, &QToolButton::clicked, this,
		&FilterReplaceDialog::addPrepopulatedFilter);
	validateRules();
}

FilterReplaceDialog::~FilterReplaceDialog()
{
	delete ui;
}

localvocal::SuppressionRules FilterReplaceDialog::rules() const
{
	localvocal::SuppressionRules draft;
	for (int row = 0; row < ui->tableWidget->rowCount(); ++row) {
		const auto *pattern = ui->tableWidget->item(row, 0);
		const auto *replacement = ui->tableWidget->item(row, 1);
		draft.emplace_back(pattern ? pattern->text().toStdString() : std::string{},
			replacement ? replacement->text().toStdString() : std::string{});
	}
	return draft;
}

void FilterReplaceDialog::validateRules()
{
	QStringList errors;
	localvocal::compile_suppression_rules(rules(), [&](std::size_t row, const char *error) {
		errors.append(tr("Rule %1: %2").arg(static_cast<qulonglong>(row))
			.arg(QString::fromUtf8(error)));
	});
	validation_status->setText(errors.isEmpty()
		? tr("Regular expressions are case-insensitive. Empty rows are ignored.")
		: tr("Invalid rules will be skipped. Correct them here:\n%1").arg(errors.join('\n')));
}

void FilterReplaceDialog::addFilter()
{
	const int row = ui->tableWidget->rowCount();
	ui->tableWidget->insertRow(row);
	ui->tableWidget->setItem(row, 0, new QTableWidgetItem());
	ui->tableWidget->setItem(row, 1, new QTableWidgetItem());
	ui->tableWidget->setCurrentCell(row, 0);
	validateRules();
}

void FilterReplaceDialog::removeFilter()
{
	const int row = ui->tableWidget->currentRow();
	if (row < 0)
		return;
	ui->tableWidget->removeRow(row);
	validateRules();
}

void FilterReplaceDialog::addPrepopulatedFilter()
{
	// add a prepopulated filter_words_replace map entry
	// check the value of the comboBox_selectPrepopulatedFilter
	// and add the corresponding filter_words_replace map entry
	std::string replace_value = "";
	std::string replace_pattern;
	const std::string selected =
		ui->comboBox_selectPrepopulatedFilter->currentText().toStdString();
	if (selected == "English Swear Words") {
		replace_pattern = "(fuck|shit|bitch|cunt|cock|dick|pussy)";
		replace_value = "****";
	} else if (selected == "English Hallucinations") {
		replace_pattern = "(Thank you|Thanks for watching|Please subscribe)";
	} else if (selected == "Korean Hallucinations") {
		replace_pattern = "MBC.*";
	}
	ui->tableWidget->insertRow(ui->tableWidget->rowCount());
	ui->tableWidget->setItem(ui->tableWidget->rowCount() - 1, 0,
				 new QTableWidgetItem(QString::fromStdString(replace_pattern)));
	ui->tableWidget->setItem(ui->tableWidget->rowCount() - 1, 1,
				 new QTableWidgetItem(QString::fromStdString(replace_value)));
	validateRules();
}
