SELECT message,
  ai_decide(message, {
    refund: 'Is a refund requested?'
  }, provider := 'ollama').refund
    AS probability
FROM (VALUES
  ('Please refund me.'),
  ('Update my email.')) t(message);
