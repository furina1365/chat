#include "SseReader.hpp"

void SseReader::feed(const QByteArray& bytes, const EventHandler& onEvent)
{
  pending_.append(bytes);
  qsizetype start = 0;
  for (qsizetype end = pending_.indexOf('\n', scanned_); end >= 0;
       end = pending_.indexOf('\n', start)) {
    QByteArray line = pending_.mid(start, end - start);
    start = end + 1;
    if (line.endsWith('\r')) line.chop(1);

    if (line.isEmpty()) {
      if (!data_.isEmpty()) {
        data_.chop(1);
        onEvent(event_, data_);
      }
      event_.clear();
      data_.clear();
      continue;
    }
    const auto separator = line.indexOf(':');
    const QByteArray field = separator < 0 ? line : line.left(separator);
    QByteArray value = separator < 0 ? QByteArray{} : line.mid(separator + 1);
    if (value.startsWith(' ')) value.remove(0, 1);
    if (field == "event") event_ = value;
    if (field == "data") {
      data_.append(value);
      data_.append('\n');
    }
  }
  pending_.remove(0, start);
  scanned_ = pending_.size();
}
