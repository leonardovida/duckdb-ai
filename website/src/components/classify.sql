SELECT message,
  ai_classify(message,
    ['billing', 'support'],
    provider := 'ollama',
    model := 'llama3.2') AS team
FROM (VALUES
  ('I was charged twice.'),
  ('I cannot sign in.')) t(message);
