#ifndef TRANSCRIBE_REQUEST_H_
#define TRANSCRIBE_REQUEST_H_

#include <string>

namespace transcribe_request {

// Queues a saved recording for transcription and tells the user what will happen. Safe on the
// input task: the card write runs on background_worker.
void RequestAsync(const std::string& recording_id);

}  // namespace transcribe_request

#endif  // TRANSCRIBE_REQUEST_H_
