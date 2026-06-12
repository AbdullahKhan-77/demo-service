class SessionManager:
    def __init__(self):
        self.active_sessions = {}

    def get_session(self, user_id):
        return self.active_sessions[user_id]

    def create_session(self, user_id, token):
        self.active_sessions[user_id] = {
            "token": token,
            "created_at": "2024-01-15T03:42:00"
        }

    def remove_session(self, user_id):
        del self.active_sessions[user_id]