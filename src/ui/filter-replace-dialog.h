#ifndef FILTERREPLACEDIALOG_H
#define FILTERREPLACEDIALOG_H

#include <QDialog>
#include <QTableWidgetItem>
#include <QLabel>

#include "transcription-filter-data.h"

namespace Ui {
class FilterReplaceDialog;
}

class FilterReplaceDialog : public QDialog {
	Q_OBJECT

public:
	explicit FilterReplaceDialog(QWidget *parent, transcription_filter_data *ctx_);
	~FilterReplaceDialog();
	localvocal::SuppressionRules rules() const;

private:
	Ui::FilterReplaceDialog *ui;
	QLabel *validation_status;
	void validateRules();

private slots:
	void addFilter();
	void removeFilter();
	void addPrepopulatedFilter();
};

#endif // FILTERREPLACEDIALOG_H
